"""Standalone verifier for relocatable target SDKs (schema=1 and schema=2).

Validates:
  - Strict JSON parsing (rejects duplicate keys) for target-sdk.json and files.json
  - Required schema=1/2 fields, profile/triple/abi/libc/machine/linkRecipe/runtimeAbi=1
  - Zero symlinks/reparse points, zero traversal/absolute paths, zero Windows-invalid
    filenames, zero case-folding collisions
  - Exact 1:1 files.json SHA-256 and byte-size inventory match
  - ELF64 LSB machine verification (EM_AARCH64=183, EM_X86_64=62) + symbol-version
    requirements (GLIBC_*, GCC_*) and zero forbidden RPATH/RUNPATH/host-path leaks
  - COFF/PE64 machine verification (0x8664) on windows-x64-gnu objects, .a archive
    members (including short imports), and .drectve sections (zero MSVC /DEFAULTLIB leaks)
  - Real format-specific link probes when enabled (PIE + DSO for ELF targets;
    EXE + DLL for windows-x64-gnu)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from typing import Any

EXPECTED_SCHEMA = 1
EXPECTED_SCHEMAS = (1, 2)
EXPECTED_RUNTIME_ABI = 1

PROFILE_EXPECTATIONS: dict[str, dict[str, Any]] = {
    "linux-arm64": {
        "triple": "aarch64-unknown-linux-gnu",
        "abi": "aapcs64",
        "libc": "glibc",
        "environment": "gnu",
        "objectFormat": "elf64-littleaarch64",
        "machine": "EM_AARCH64",
        "elfMachineId": 183,
        "interpreter": "/lib/ld-linux-aarch64.so.1",
        "readelfMachine": "AArch64",
        "linkRecipe": "elf-gnu",
        "format": "elf",
        "allowedSchemas": (1, 2),
        "qemuBin": "qemu-aarch64",
    },
    "linux-x64": {
        "triple": "x86_64-unknown-linux-gnu",
        "abi": "sysv",
        "libc": "glibc",
        "environment": "gnu",
        "objectFormat": "elf64-x86-64",
        "machine": "EM_X86_64",
        "elfMachineId": 62,
        "interpreter": "/lib64/ld-linux-x86-64.so.2",
        "readelfMachine": "Advanced Micro Devices X86-64",
        "linkRecipe": "elf-gnu",
        "format": "elf",
        "allowedSchemas": (1, 2),
        "qemuBin": "qemu-x86_64",
    },
    "windows-x64-gnu": {
        "triple": "x86_64-w64-windows-gnu",
        "abi": "gnu",
        "libc": "ucrt",
        "environment": "ucrt",
        "objectFormat": "coff-x86-64",
        "machine": "IMAGE_FILE_MACHINE_AMD64",
        "coffMachineId": 0x8664,
        "interpreter": "",
        "readelfMachine": "COFF-x86-64",
        "linkRecipe": "coff-gnu",
        "format": "coff",
        "allowedSchemas": (2,),
        "qemuBin": "",
    },
}

FORBIDDEN_MSVC_DEFAULTLIB_RE = re.compile(
    r"[-/](?:DEFAULTLIB):\"?(?:libcmt\w*|msvcrt\w*|libcpmt\w*|msvcprt\w*|oldnames)(?:\.lib)?\"?",
    re.IGNORECASE,
)
FORBIDDEN_MSVC_DLL_RE = re.compile(
    r"^(?:vcruntime140\w*|msvcp140\w*|msvcr\d+\w*|libcmt\w*|msvcrt)\.dll$",
    re.IGNORECASE,
)

REQUIRED_RUNTIME_VARIANTS = ("O0", "O0_TRACE", "O2", "O2_TRACE")
MINGW_EMPTY_STUB_ARCHIVES: frozenset[str] = frozenset({
    "libdelayimp.a",
    "libssp.a",
    "libssp_nonshared.a",
})
SUPPORTED_MANDATORY_EXTENSIONS: frozenset[str] = frozenset()
GLIBC_EMPTY_STUB_ARCHIVES: frozenset[str] = frozenset({
    "libanl.a",
    "libdl.a",
    "libpthread.a",
    "libpthread_nonshared.a",
    "librt.a",
    "libutil.a",
})

REQUIRED_MANIFEST_KEYS = (
    "schema",
    "id",
    "profile",
    "triple",
    "abi",
    "libc",
    "glibcFloor",
    "cpu",
    "objectFormat",
    "machine",
    "interpreter",
    "sysroot",
    "includeRoots",
    "libraryRoots",
    "runtimeAbi",
    "compilerSupportRuntime",
    "cxxRuntimePolicy",
    "runtimeVariants",
    "builtins",
    "licenses",
    "inventory",
)

WINDOWS_RESERVED_NAMES = frozenset({
    "CON", "PRN", "AUX", "NUL",
    *(f"COM{i}" for i in range(1, 10)),
    *(f"LPT{i}" for i in range(1, 10)),
})
WINDOWS_INVALID_CHARS = set('<>:"|?*')
WINDOWS_DRIVE_RE = re.compile(r"(?<![A-Za-z0-9_])[A-Za-z]:[\\/]")
FORBIDDEN_LINKER_SCRIPT_PREFIXES = (
    "/usr/aarch64-linux-gnu/",
    "/usr/x86_64-linux-gnu/",
    "/usr/lib/gcc-cross/",
    "/usr/lib/gcc/",
    "/usr/lib/x86_64-linux-gnu/",
    "/lib/x86_64-linux-gnu/",
    "/lib/aarch64-linux-gnu/",
    "/usr/x86_64-w64-mingw32/",
    "/home/",
    "/root/",
)


class SdkVerifyError(ValueError):
    """Raised when an SDK fails structural, integrity, or probe verification."""


def _loads_strict(path: Path) -> dict[str, Any]:
    def no_dup_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        obj: dict[str, Any] = {}
        for key, value in pairs:
            if key in obj:
                raise SdkVerifyError(f"duplicate JSON key {key!r} in {path}")
            obj[key] = value
        return obj

    try:
        raw = path.read_bytes().decode("utf-8")
        data = json.loads(raw, object_pairs_hook=no_dup_pairs)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SdkVerifyError(f"invalid JSON in {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise SdkVerifyError(f"expected JSON object in {path}")
    return data


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def _validate_rel_path(rel_path: str, label: str) -> None:
    if not isinstance(rel_path, str) or not rel_path:
        raise SdkVerifyError(f"empty or non-string {label}: {rel_path!r}")
    if rel_path.startswith("/") or rel_path.startswith("\\") or "\x00" in rel_path or "\\" in rel_path:
        raise SdkVerifyError(f"invalid absolute/backslash {label}: {rel_path!r}")
    if len(rel_path) >= 2 and rel_path[1] == ":" and rel_path[0].isalpha():
        raise SdkVerifyError(f"Windows drive path forbidden in {label}: {rel_path!r}")
    for part in rel_path.split("/"):
        if not part or part in {".", ".."}:
            raise SdkVerifyError(f"path traversal or empty component in {label}: {rel_path!r}")
        if part.endswith(" ") or part.endswith("."):
            raise SdkVerifyError(f"Windows-invalid trailing space/dot in {label}: {rel_path!r}")
        if any(ch in WINDOWS_INVALID_CHARS or ord(ch) < 0x20 for ch in part):
            raise SdkVerifyError(f"Windows-invalid character in {label}: {rel_path!r}")
        if part.split(".", 1)[0].upper() in WINDOWS_RESERVED_NAMES:
            raise SdkVerifyError(f"Windows reserved name in {label}: {rel_path!r}")


def _check_elf64_machine(data: bytes, expected_machine: int, label: str) -> tuple[int, int]:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise SdkVerifyError(f"invalid or truncated ELF in {label}")
    if data[4] != 2 or data[5] != 1:
        raise SdkVerifyError(f"expected ELF64 LSB in {label}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_machine != expected_machine:
        raise SdkVerifyError(
            f"wrong ELF machine in {label}: got {e_machine}, expected {expected_machine}"
        )
    return e_type, e_machine


def _check_coff_object(
    data: bytes,
    expected_machine: int,
    label: str,
    *,
    forbid_msvc_defaultlib: bool = True,
) -> None:
    """Validate COFF object or short import header machine and .drectve section."""
    if len(data) < 20:
        raise SdkVerifyError(f"truncated COFF object in {label}")
    sig1, sig2 = struct.unpack_from("<HH", data, 0)
    if sig1 == 0 and sig2 == 0xFFFF:
        imp_machine = struct.unpack_from("<H", data, 6)[0]
        if imp_machine != expected_machine:
            raise SdkVerifyError(
                f"wrong COFF import machine in {label}: got 0x{imp_machine:04x}, expected 0x{expected_machine:04x}"
            )
        return
    machine, num_sections, _ts, _sym_ptr, _num_syms, opt_hdr_size, _chars = struct.unpack_from("<HHIIIHH", data, 0)
    if machine != expected_machine:
        raise SdkVerifyError(
            f"wrong COFF machine in {label}: got 0x{machine:04x}, expected 0x{expected_machine:04x}"
        )
    if not forbid_msvc_defaultlib:
        return
    sec_table_off = 20 + opt_hdr_size
    for idx in range(num_sections):
        off = sec_table_off + idx * 40
        if off + 40 > len(data):
            raise SdkVerifyError(f"truncated COFF section header in {label}")
        raw_name = data[off:off + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        if raw_name == ".drectve":
            size_raw = struct.unpack_from("<I", data, off + 16)[0]
            ptr_raw = struct.unpack_from("<I", data, off + 20)[0]
            if ptr_raw + size_raw > len(data):
                raise SdkVerifyError(f"truncated .drectve section in {label}")
            text = data[ptr_raw:ptr_raw + size_raw].decode("utf-8", errors="replace")
            match = FORBIDDEN_MSVC_DEFAULTLIB_RE.search(text)
            if match:
                raise SdkVerifyError(
                    f"forbidden MSVC directive {match.group(0)!r} in {label}"
                )


def _check_ar_members_coff(archive_path: Path, expected_machine: int, label: str) -> int:
    """Parse GNU/COFF ar archive directly and verify every member machine and .drectve."""
    raw = archive_path.read_bytes()
    if len(raw) < 8 or raw[:8] != b"!<arch>\n":
        raise SdkVerifyError(f"invalid ar archive magic in {label}")
    pos = 8
    strtab = b""
    member_count = 0
    while pos < len(raw):
        if pos + 60 > len(raw):
            raise SdkVerifyError(f"truncated ar header in {label}")
        hdr = raw[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            raise SdkVerifyError(f"corrupt ar header terminator in {label}")
        raw_name = hdr[:16].decode("ascii", errors="replace").strip()
        try:
            size = int(hdr[48:58].decode("ascii").strip())
        except ValueError as exc:
            raise SdkVerifyError(f"invalid ar member size in {label}") from exc
        data_start = pos + 60
        data_end = data_start + size
        if data_end > len(raw):
            raise SdkVerifyError(f"truncated ar member {raw_name!r} in {label}")
        payload = raw[data_start:data_end]
        pos = data_end + (size & 1)

        if raw_name in ("/", "/SYM64/", "SYMDEF", "SYMDEF SORTED"):
            continue
        if raw_name == "//":
            strtab = payload
            continue
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            offset = int(raw_name[1:])
            end = strtab.find(b"/\n", offset)
            if end < 0:
                end = strtab.find(b"\n", offset)
            name = strtab[offset:end if end >= 0 else len(strtab)].decode("utf-8", errors="replace").rstrip("/")
        else:
            name = raw_name.rstrip("/")
        _check_coff_object(payload, expected_machine, f"{label}({name})", forbid_msvc_defaultlib=True)
        member_count += 1
    if member_count == 0:
        raise SdkVerifyError(f"empty archive (zero COFF members) in {label}")
    return member_count


def _parse_pe32_plus_imports(data: bytes, label: str) -> tuple[int, int, list[str]]:
    """Pure-Python PE32+ header & import directory parser. Returns (machine, characteristics, dll_names)."""
    if len(data) < 64 or data[:2] != b"MZ":
        raise SdkVerifyError(f"invalid or truncated PE (missing MZ) in {label}")
    pe_off = struct.unpack_from("<I", data, 60)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise SdkVerifyError(f"invalid PE signature in {label}")
    machine, num_sections, _ts, _sym_ptr, _num_syms, opt_size, characteristics = struct.unpack_from(
        "<HHIIIHH", data, pe_off + 4
    )
    opt_off = pe_off + 24
    if opt_off + opt_size > len(data) or opt_size < 112:
        raise SdkVerifyError(f"truncated PE optional header in {label}")
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x20B:
        raise SdkVerifyError(f"expected PE32+ (0x20b) in {label}, got 0x{magic:04x}")
    sec_off = opt_off + opt_size
    sections: list[tuple[int, int, int, int]] = []
    for i in range(num_sections):
        off = sec_off + i * 40
        if off + 40 > len(data):
            raise SdkVerifyError(f"truncated PE section table in {label}")
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((vaddr, max(vsize, raw_size), raw_ptr, raw_size))

    def rva_to_off(rva: int) -> int | None:
        for vaddr, span, raw_ptr, raw_size in sections:
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta < raw_size and raw_ptr + delta < len(data):
                    return raw_ptr + delta
        return None

    def read_cstr(off: int) -> str:
        end = data.find(b"\x00", off)
        return data[off:end if end >= 0 else len(data)].decode("ascii", errors="replace")

    dlls: list[str] = []
    num_rvas = struct.unpack_from("<I", data, opt_off + 108)[0]
    if num_rvas > 1:
        imp_rva, imp_size = struct.unpack_from("<II", data, opt_off + 112 + 8)
        if imp_rva and imp_size:
            cur = rva_to_off(imp_rva)
            if cur is not None:
                while cur + 20 <= len(data):
                    desc = struct.unpack_from("<IIIII", data, cur)
                    if desc == (0, 0, 0, 0, 0):
                        break
                    name_off = rva_to_off(desc[3])
                    if name_off is not None:
                        dlls.append(read_cstr(name_off))
                    cur += 20
    return machine, characteristics, dlls


def _check_elf64_dynamic_leaks(data: bytes, label: str) -> None:
    """Pure-Python check for forbidden host/builder RPATH/RUNPATH entries in ELF64 LSB binaries."""
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    dyn_off = 0
    dyn_size = 0
    phdrs: list[tuple[int, int, int, int]] = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            break
        p_type, _p_flags, p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from("<IIQQQQ", data, off)
        phdrs.append((p_type, p_offset, p_vaddr, p_filesz))
        if p_type == 2:  # PT_DYNAMIC
            dyn_off, dyn_size = p_offset, p_filesz
    if not dyn_off or dyn_off + dyn_size > len(data):
        return
    strtab_vaddr = 0
    rpath_offs: list[tuple[str, int]] = []
    for pos in range(dyn_off, dyn_off + dyn_size, 16):
        if pos + 16 > len(data):
            break
        d_tag, d_val = struct.unpack_from("<qQ", data, pos)
        if d_tag == 0:
            break
        if d_tag == 5:  # DT_STRTAB
            strtab_vaddr = d_val
        elif d_tag == 15:  # DT_RPATH
            rpath_offs.append(("RPATH", d_val))
        elif d_tag == 29:  # DT_RUNPATH
            rpath_offs.append(("RUNPATH", d_val))
    if not rpath_offs or not strtab_vaddr:
        return
    strtab_off = None
    for p_type, p_offset, p_vaddr, p_filesz in phdrs:
        if p_type == 1 and p_vaddr <= strtab_vaddr < p_vaddr + p_filesz:
            strtab_off = p_offset + (strtab_vaddr - p_vaddr)
            break
    if strtab_off is None:
        return
    for kind, s_off in rpath_offs:
        start = strtab_off + s_off
        if start >= len(data):
            continue
        end = data.find(b"\x00", start)
        val = data[start:end if end >= 0 else len(data)].decode("utf-8", errors="replace")
        for forbidden in FORBIDDEN_LINKER_SCRIPT_PREFIXES:
            if forbidden in val:
                raise SdkVerifyError(f"forbidden host path {forbidden!r} leaked in {kind} of {label}: {val!r}")
        if WINDOWS_DRIVE_RE.search(val):
            raise SdkVerifyError(f"Windows drive path leaked in {kind} of {label}: {val!r}")


def _check_ar_members_elf(archive_path: Path, expected_machine: int, label: str) -> int:
    """Parse Unix ar archive directly (no external dependency) and verify every ELF member."""
    raw = archive_path.read_bytes()
    if len(raw) < 8 or raw[:8] != b"!<arch>\n":
        raise SdkVerifyError(f"invalid ar archive magic in {label}")
    pos = 8
    strtab = b""
    member_count = 0
    while pos < len(raw):
        if pos + 60 > len(raw):
            raise SdkVerifyError(f"truncated ar header in {label}")
        hdr = raw[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            raise SdkVerifyError(f"corrupt ar header terminator in {label}")
        raw_name = hdr[:16].decode("ascii", errors="replace").strip()
        try:
            size = int(hdr[48:58].decode("ascii").strip())
        except ValueError as exc:
            raise SdkVerifyError(f"invalid ar member size in {label}") from exc
        data_start = pos + 60
        data_end = data_start + size
        if data_end > len(raw):
            raise SdkVerifyError(f"truncated ar member {raw_name!r} in {label}")
        payload = raw[data_start:data_end]
        pos = data_end + (size & 1)

        if raw_name in ("/", "/SYM64/", "SYMDEF", "SYMDEF SORTED"):
            continue
        if raw_name == "//":
            strtab = payload
            continue
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            offset = int(raw_name[1:])
            end = strtab.find(b"/\n", offset)
            if end < 0:
                end = strtab.find(b"\n", offset)
            name = strtab[offset:end if end >= 0 else len(strtab)].decode("utf-8", errors="replace").rstrip("/")
        else:
            name = raw_name.rstrip("/")
        if payload[:4] == b"\x7fELF":
            _check_elf64_machine(payload, expected_machine, f"{label}({name})")
            member_count += 1
        else:
            raise SdkVerifyError(f"non-ELF archive member {name!r} in {label}")
    if member_count == 0:
        raise SdkVerifyError(f"empty archive (zero ELF members) in {label}")
    return member_count


def _scan_sdk_tree(sdk_dir: Path) -> dict[str, Path]:
    if not sdk_dir.exists():
        raise SdkVerifyError(f"SDK directory does not exist: {sdk_dir}")
    top_info = sdk_dir.lstat()
    if stat.S_ISLNK(top_info.st_mode) or not stat.S_ISDIR(top_info.st_mode):
        raise SdkVerifyError(f"SDK root must be a regular directory: {sdk_dir}")

    files: dict[str, Path] = {}
    seen_lower: dict[str, str] = {}

    for dirpath, dirnames, filenames in os.walk(sdk_dir, followlinks=False):
        dirnames.sort()
        filenames.sort()
        for name in dirnames + filenames:
            full = Path(dirpath) / name
            info = full.lstat()
            if stat.S_ISLNK(info.st_mode) or (getattr(info, "st_file_attributes", 0) & 0x400):
                raise SdkVerifyError(f"symlink or reparse point forbidden in SDK: {full}")
            rel = full.relative_to(sdk_dir).as_posix()
            _validate_rel_path(rel, "SDK entry")
            key = rel.lower()
            prev = seen_lower.get(key)
            if prev is not None and prev != rel:
                raise SdkVerifyError(f"case-folding collision in SDK: {prev!r} vs {rel!r}")
            seen_lower[key] = rel
            if stat.S_ISREG(info.st_mode):
                files[rel] = full
            elif not stat.S_ISDIR(info.st_mode):
                raise SdkVerifyError(f"non-regular file forbidden in SDK: {rel}")
    return files


def _validate_artifact_entry(entry: Any, label: str, files: dict[str, Path]) -> str:
    if not isinstance(entry, dict):
        raise SdkVerifyError(f"{label} must be an object {{path, sha256, pic}}")
    for req in ("path", "sha256", "pic"):
        if req not in entry:
            raise SdkVerifyError(f"{label} missing required field {req!r}")
    rel = entry["path"]
    sha = entry["sha256"]
    pic = entry["pic"]
    _validate_rel_path(rel, f"{label}.path")
    if not isinstance(pic, bool):
        raise SdkVerifyError(f"{label}.pic must be a boolean")
    if not isinstance(sha, str) or len(sha) != 64 or not all(c in "0123456789abcdef" for c in sha):
        raise SdkVerifyError(f"{label}.sha256 must be a 64-char lowercase hex digest")
    if rel not in files:
        raise SdkVerifyError(f"missing {label} file: {rel}")
    actual_sha = _sha256_file(files[rel])
    if actual_sha != sha:
        raise SdkVerifyError(f"{label} sha256 mismatch for {rel}: expected {sha}, got {actual_sha}")
    return rel


def _validate_manifest(manifest: dict[str, Any], sdk_dir: Path, files: dict[str, Path]) -> dict[str, Any]:
    for key in REQUIRED_MANIFEST_KEYS:
        if key not in manifest:
            raise SdkVerifyError(f"missing required key {key!r} in target-sdk.json")

    schema = manifest["schema"]
    if type(schema) is not int or schema not in EXPECTED_SCHEMAS:
        raise SdkVerifyError(f"unsupported target-sdk.json schema: {schema!r}")
    if manifest["runtimeAbi"] != EXPECTED_RUNTIME_ABI or type(manifest["runtimeAbi"]) is not int:
        raise SdkVerifyError(f"unsupported runtimeAbi: {manifest['runtimeAbi']!r}")

    if "mandatoryExtensions" in manifest:
        mand_ext = manifest["mandatoryExtensions"]
        if not isinstance(mand_ext, list):
            raise SdkVerifyError("target-sdk.json mandatoryExtensions must be a list")
        for ext in mand_ext:
            if not isinstance(ext, str):
                raise SdkVerifyError("target-sdk.json mandatoryExtensions entries must be strings")
            if ext not in SUPPORTED_MANDATORY_EXTENSIONS:
                raise SdkVerifyError(f"unsupported mandatory SDK extension: {ext!r}")
    if "optionalExtensions" in manifest and not isinstance(manifest["optionalExtensions"], list):
        raise SdkVerifyError("target-sdk.json optionalExtensions must be a list")

    if not isinstance(manifest["id"], str) or not manifest["id"].strip():
        raise SdkVerifyError(f"invalid target-sdk.json id: {manifest['id']!r}")
    profile = manifest["profile"]
    if profile not in PROFILE_EXPECTATIONS:
        raise SdkVerifyError(f"unsupported profile: {profile!r}")
    expected = PROFILE_EXPECTATIONS[profile]
    if schema not in expected["allowedSchemas"]:
        raise SdkVerifyError(
            f"target-sdk.json schema {schema} is not allowed for profile {profile!r} "
            f"(allowed: {list(expected['allowedSchemas'])})"
        )
    for field in ("triple", "abi", "libc", "objectFormat", "machine", "interpreter"):
        if manifest[field] != expected[field]:
            raise SdkVerifyError(
                f"target-sdk.json {field} mismatch: got {manifest[field]!r}, expected {expected[field]!r}"
            )
    if schema == 2:
        link_recipe = manifest.get("linkRecipe")
        if link_recipe != expected["linkRecipe"]:
            raise SdkVerifyError(
                f"target-sdk.json linkRecipe mismatch: got {link_recipe!r}, expected {expected['linkRecipe']!r}"
            )
        if "environment" in manifest and manifest["environment"] != expected["environment"]:
            raise SdkVerifyError(
                f"target-sdk.json environment mismatch: got {manifest['environment']!r}, "
                f"expected {expected['environment']!r}"
            )
        if expected["format"] == "coff":
            if manifest["interpreter"] != "":
                raise SdkVerifyError(f"COFF target must have empty interpreter, got {manifest['interpreter']!r}")
            if "coffMachineId" in manifest and manifest["coffMachineId"] != expected["coffMachineId"]:
                raise SdkVerifyError(
                    f"target-sdk.json coffMachineId mismatch: got {manifest['coffMachineId']!r}, "
                    f"expected {expected['coffMachineId']!r}"
                )
        elif not manifest["interpreter"].startswith("/"):
            raise SdkVerifyError(f"ELF target requires absolute interpreter, got {manifest['interpreter']!r}")

    if manifest["compilerSupportRuntime"] not in ("libgcc", "compiler-rt"):
        raise SdkVerifyError(f"invalid compilerSupportRuntime: {manifest['compilerSupportRuntime']!r}")
    if manifest["cxxRuntimePolicy"] not in ("none", "libstdc++", "libc++"):
        raise SdkVerifyError(f"invalid cxxRuntimePolicy: {manifest['cxxRuntimePolicy']!r}")

    _validate_rel_path(manifest["sysroot"], "sysroot")
    if not (sdk_dir / manifest["sysroot"]).is_dir():
        raise SdkVerifyError(f"missing sysroot directory: {manifest['sysroot']}")
    _validate_rel_path(manifest["inventory"], "inventory")

    for field in ("includeRoots", "libraryRoots", "licenses"):
        roots = manifest[field]
        if not isinstance(roots, list) or not roots:
            raise SdkVerifyError(f"expected non-empty list for {field}")
        for entry in roots:
            _validate_rel_path(entry, field)

    for entry in manifest["includeRoots"] + manifest["libraryRoots"]:
        target = sdk_dir / entry
        if not target.is_dir():
            raise SdkVerifyError(f"missing SDK directory referenced by manifest: {entry}")

    variants = manifest["runtimeVariants"]
    if not isinstance(variants, dict):
        raise SdkVerifyError("runtimeVariants must be an object")
    for req in REQUIRED_RUNTIME_VARIANTS:
        if req not in variants:
            raise SdkVerifyError(f"missing required runtime variant: {req}")
    for var_name, var_entry in variants.items():
        _validate_artifact_entry(var_entry, f"runtimeVariants.{var_name}", files)

    _validate_artifact_entry(manifest["builtins"], "builtins", files)
    for lic in manifest["licenses"]:
        if lic not in files:
            raise SdkVerifyError(f"missing license file: {lic}")

    return expected


def _verify_inventory(manifest: dict[str, Any], sdk_dir: Path, files: dict[str, Path]) -> None:
    inv_rel = manifest["inventory"]
    if inv_rel not in files:
        raise SdkVerifyError(f"missing inventory file: {inv_rel}")
    inv = _loads_strict(sdk_dir / inv_rel)
    if type(inv.get("schema")) is not int or inv.get("schema") not in EXPECTED_SCHEMAS:
        raise SdkVerifyError(f"unsupported inventory schema: {inv.get('schema')!r}")
    if inv.get("algorithm") != "sha256":
        raise SdkVerifyError(f"unsupported inventory algorithm: {inv.get('algorithm')!r}")
    entries = inv.get("files")
    if not isinstance(entries, list) or not entries:
        raise SdkVerifyError("inventory 'files' must be a non-empty list")

    pending = {rel for rel in files if rel != inv_rel}
    seen_lower: set[str] = set()
    for item in entries:
        if not isinstance(item, dict):
            raise SdkVerifyError("inventory entry must be an object")
        for key in ("path", "kind", "size", "sha256"):
            if key not in item:
                raise SdkVerifyError(f"inventory entry missing {key!r}")
        if item["kind"] != "file":
            raise SdkVerifyError(f"unsupported inventory entry kind for {item['path']!r}: {item['kind']!r}")
        rel = item["path"]
        _validate_rel_path(rel, "inventory path")
        if rel.lower() in seen_lower:
            raise SdkVerifyError(f"duplicate/case-colliding inventory entry: {rel!r}")
        seen_lower.add(rel.lower())
        if rel not in pending:
            raise SdkVerifyError(f"inventory references missing or duplicate file: {rel!r}")
        expected_size = item["size"]
        expected_sha = item["sha256"]
        if type(expected_size) is not int or expected_size < 0:
            raise SdkVerifyError(f"invalid size for {rel!r}: {expected_size!r}")
        if (not isinstance(expected_sha, str) or len(expected_sha) != 64
                or not all(c in "0123456789abcdef" for c in expected_sha)):
            raise SdkVerifyError(f"invalid sha256 for {rel!r}: {expected_sha!r}")
        disk_path = files[rel]
        actual_size = disk_path.stat().st_size
        if actual_size != expected_size:
            raise SdkVerifyError(f"size mismatch for {rel!r}: expected {expected_size}, got {actual_size}")
        actual_sha = _sha256_file(disk_path)
        if actual_sha != expected_sha:
            raise SdkVerifyError(f"sha256 mismatch for {rel!r}: expected {expected_sha}, got {actual_sha}")
        pending.remove(rel)

    if pending:
        raise SdkVerifyError(f"uninventoried file(s) present in SDK: {sorted(pending)[0]!r}")


def _verify_coff_and_directives(
    manifest: dict[str, Any],
    sdk_dir: Path,
    files: dict[str, Path],
    expected: dict[str, Any],
) -> None:
    del sdk_dir
    machine_id = expected["coffMachineId"]

    for var_name, var_entry in manifest["runtimeVariants"].items():
        rel = var_entry["path"]
        _check_coff_object(files[rel].read_bytes(), machine_id, f"runtimeVariants.{var_name} ({rel})")

    builtins_rel = manifest["builtins"]["path"]
    _check_ar_members_coff(files[builtins_rel], machine_id, builtins_rel)

    for rel, path in sorted(files.items()):
        if not rel.startswith("sysroot/lib/"):
            continue
        if rel.endswith(".o"):
            _check_coff_object(path.read_bytes(), machine_id, rel)
        elif rel.endswith(".a"):
            raw = path.read_bytes()
            if raw[:8] == b"!<arch>\n":
                if len(raw) <= 8:
                    if Path(rel).name in MINGW_EMPTY_STUB_ARCHIVES:
                        continue  # known MinGW-w64/llvm-mingw empty stub archive
                    raise SdkVerifyError(f"unexpected empty archive in {rel}")
                _check_ar_members_coff(path, machine_id, rel)
            else:
                raise SdkVerifyError(f"invalid ar archive magic in {rel}")

    for rel in manifest.get("vendor", []):
        _validate_rel_path(rel, "vendor")
        if rel not in files:
            raise SdkVerifyError(f"missing vendor file: {rel}")
        if rel.endswith(".a"):
            _check_ar_members_coff(files[rel], machine_id, rel)
        elif rel.endswith(".o"):
            _check_coff_object(files[rel].read_bytes(), machine_id, rel)


def _verify_elf_and_scripts(
    manifest: dict[str, Any],
    sdk_dir: Path,
    files: dict[str, Path],
    expected: dict[str, Any],
) -> None:
    machine_id = expected["elfMachineId"]

    for var_name, var_entry in manifest["runtimeVariants"].items():
        rel = var_entry["path"]
        data = files[rel].read_bytes()
        _check_elf64_machine(data, machine_id, f"runtimeVariants.{var_name} ({rel})")

    builtins_rel = manifest["builtins"]["path"]
    _check_ar_members_elf(files[builtins_rel], machine_id, builtins_rel)

    for rel, path in sorted(files.items()):
        if not rel.startswith("sysroot/lib/"):
            continue
        if rel.endswith(".o"):
            _check_elf64_machine(path.read_bytes(), machine_id, rel)
        elif rel.endswith(".a"):
            raw = path.read_bytes()
            if raw[:8] == b"!<arch>\n":
                if len(raw) <= 8:
                    if Path(rel).name in GLIBC_EMPTY_STUB_ARCHIVES:
                        continue  # known glibc empty stub archive
                    raise SdkVerifyError(f"unexpected empty archive in {rel}")
                _check_ar_members_elf(path, machine_id, rel)
            elif raw[:4] == b"\x7fELF":
                _check_elf64_machine(raw, machine_id, rel)  # e.g. glibc libmcheck.a
            elif len(raw) <= 8192:
                text = raw.decode("utf-8", errors="replace")
                if not any(tok in text for tok in ("GROUP", "INPUT", "OUTPUT_FORMAT")):
                    raise SdkVerifyError(f"invalid archive or linker script in {rel}")
                for prefix in FORBIDDEN_LINKER_SCRIPT_PREFIXES:
                    if prefix in text:
                        raise SdkVerifyError(f"host path {prefix!r} leaked in linker script {rel}")
                if WINDOWS_DRIVE_RE.search(text):
                    raise SdkVerifyError(f"Windows drive path leaked in linker script {rel}")
            else:
                raise SdkVerifyError(f"invalid ar archive magic in {rel}")
        elif rel.endswith(".so"):
            raw = path.read_bytes()
            if raw[:4] == b"\x7fELF":
                _check_elf64_machine(raw, machine_id, rel)
                _check_elf64_dynamic_leaks(raw, rel)
            elif len(raw) <= 8192:
                text = raw.decode("utf-8", errors="replace")
                for prefix in FORBIDDEN_LINKER_SCRIPT_PREFIXES:
                    if prefix in text:
                        raise SdkVerifyError(f"host path {prefix!r} leaked in linker script {rel}")
                if WINDOWS_DRIVE_RE.search(text):
                    raise SdkVerifyError(f"Windows drive path leaked in linker script {rel}")
        elif rel.endswith(".so.6") or ".so." in Path(rel).name:
            raw = path.read_bytes()
            if raw[:4] == b"\x7fELF":
                _check_elf64_machine(raw, machine_id, rel)
                _check_elf64_dynamic_leaks(raw, rel)

    for rel in manifest.get("vendor", []):
        _validate_rel_path(rel, "vendor")
        if rel not in files:
            raise SdkVerifyError(f"missing vendor file: {rel}")
        if rel.endswith(".a"):
            _check_ar_members_elf(files[rel], machine_id, rel)
        elif rel.endswith(".o"):
            _check_elf64_machine(files[rel].read_bytes(), machine_id, rel)


def _find_tool(explicit: str | None, candidates: tuple[str, ...]) -> str:
    if explicit:
        found = shutil.which(explicit) or (explicit if Path(explicit).is_file() else None)
        if not found:
            raise SdkVerifyError(f"tool not found: {explicit}")
        # Preserve symlink basename (e.g. ld.lld-23, llvm-readelf-23); multi-call binaries inspect argv[0].
        return os.path.abspath(found)
    for name in candidates:
        found = shutil.which(name)
        if found:
            return os.path.abspath(found)
    raise SdkVerifyError(f"required tool not found (tried: {', '.join(candidates)})")


def _run(cmd: list[str], *, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=120,
    )
    if proc.returncode != 0:
        raise SdkVerifyError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"stdout: {proc.stdout[:1000]}\nstderr: {proc.stderr[:1000]}"
        )
    return proc


def _sanitized_probe_env() -> dict[str, str]:
    return {
        k: v
        for k, v in os.environ.items()
        if k not in {
            "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
            "LIBRARY_PATH", "INCLUDE", "LIB", "LIBPATH", "LD_LIBRARY_PATH",
        }
        and not k.startswith("PKG_CONFIG_")
    }


def _readelf_output(readelf: str, binary: Path, flags: list[str], env: dict[str, str]) -> str:
    cmd = [readelf]
    if Path(readelf).name.lower().startswith("llvm-readobj"):
        cmd.append("--elf-output-style=GNU")
    cmd.extend(flags)
    cmd.append(str(binary))
    return _run(cmd, env=env).stdout


def _version_tuple(label: str) -> tuple[int, ...]:
    nums = re.findall(r"\d+", label)
    return tuple(int(n) for n in nums)


def _extract_symbol_versions(readelf: str, binary: Path, env: dict[str, str]) -> list[str]:
    out = _readelf_output(readelf, binary, ["-V"], env)
    found: set[str] = set()
    for match in re.finditer(r"(?:GLIBC|GCC|CXXABI|GLIBCXX)_\d+(?:\.\d+)+", out):
        found.add(match.group(0))
    return sorted(found)


def _check_glibc_floor(versions: list[str], glibc_floor: str, label: str) -> None:
    """Reject any required GLIBC_* symbol version newer than manifest glibcFloor."""
    floor_tuple = _version_tuple(glibc_floor)
    if not floor_tuple:
        raise SdkVerifyError(f"invalid glibcFloor {glibc_floor!r} when checking {label}")
    for sym in versions:
        if not sym.startswith("GLIBC_"):
            continue
        ver_tuple = _version_tuple(sym)
        if ver_tuple > floor_tuple:
            raise SdkVerifyError(
                f"{label} requires {sym}, exceeding declared glibcFloor {glibc_floor}"
            )


def _probe_link_and_inspect_coff(
    *,
    sdk_dir: Path,
    manifest: dict[str, Any],
    expected: dict[str, Any],
    clang: str,
    lld: str,
) -> dict[str, Any]:
    env = _sanitized_probe_env()
    sysroot = sdk_dir / manifest["sysroot"]
    triple = manifest["triple"]
    lib_dirs = [sdk_dir / rel for rel in manifest["libraryRoots"]]
    runtime_o2 = sdk_dir / manifest["runtimeVariants"]["O2"]["path"]
    builtins_a = sdk_dir / manifest["builtins"]["path"]

    for req in (runtime_o2, builtins_a):
        if not req.is_file():
            raise SdkVerifyError(f"probe prerequisite missing: {req}")

    with tempfile.TemporaryDirectory(prefix="agni sdk pe probe ") as td:
        work = Path(td)
        exe_src = work / "probe.c"
        exe_src.write_text(
            "#include <stddef.h>\n"
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "extern int agni_rt_os_random(unsigned char* out, size_t len);\n"
            "int main(void) {\n"
            "    unsigned char buf[8] = {0};\n"
            "    if (agni_rt_os_random(buf, sizeof(buf)) != 0) return 11;\n"
            "    return 42;\n"
            "}\n",
            encoding="utf-8",
        )
        dll_src = work / "probe_dll.c"
        dll_src.write_text(
            "__declspec(dllexport) int agni_sdk_probe_add(int a, int b) { return a + b; }\n",
            encoding="utf-8",
        )
        exe_obj = work / "probe.o"
        dll_obj = work / "probe_dll.o"
        exe_out = work / "probe.exe"
        dll_out = work / "probe.dll"

        compile_base = [
            clang,
            "--no-default-config",
            f"--target={triple}",
            f"--sysroot={sysroot}",
            "-O2",
        ]
        _run([*compile_base, "-c", str(exe_src), "-o", str(exe_obj)], env=env)
        _run([*compile_base, "-c", str(dll_src), "-o", str(dll_obj)], env=env)
        _check_coff_object(exe_obj.read_bytes(), expected["coffMachineId"], "probe.o")
        _check_coff_object(dll_obj.read_bytes(), expected["coffMachineId"], "probe_dll.o")

        lib_flags = [f"-L{d}" for d in lib_dirs]
        has_libgcc = any((d / "libgcc.a").is_file() for d in lib_dirs)
        link_base = [
            clang,
            "--no-default-config",
            f"--target={triple}",
            f"--sysroot={sysroot}",
            "-fuse-ld=lld",
            f"--ld-path={lld}",
            *lib_flags,
        ]
        tail_libs: list[str] = []
        if not has_libgcc:
            link_base.append("-nodefaultlibs")
            tail_libs = [
                "-lmingw32", "-lmingwex", "-lucrt",
                "-lkernel32", "-lsynchronization", "-ladvapi32", "-lbcrypt", "-lws2_32",
            ]
            if any((d / "libclang_rt.builtins-x86_64.a").is_file() for d in lib_dirs):
                tail_libs.append("-lclang_rt.builtins-x86_64")
            if any((d / "libunwind.a").is_file() for d in lib_dirs):
                tail_libs.append("-lunwind")
        _run(
            [*link_base, str(exe_obj), str(runtime_o2), str(builtins_a), *tail_libs, "-o", str(exe_out)],
            env=env,
        )
        _run(
            [*link_base, "-shared", str(dll_obj), str(runtime_o2), str(builtins_a), *tail_libs, "-o", str(dll_out)],
            env=env,
        )

        exe_mach, exe_chars, exe_dlls = _parse_pe32_plus_imports(exe_out.read_bytes(), "probe.exe")
        dll_mach, dll_chars, dll_dlls = _parse_pe32_plus_imports(dll_out.read_bytes(), "probe.dll")
        if exe_mach != expected["coffMachineId"] or dll_mach != expected["coffMachineId"]:
            raise SdkVerifyError(f"PE probe machine mismatch: exe=0x{exe_mach:04x} dll=0x{dll_mach:04x}")
        if (dll_chars & 0x2000) == 0:
            raise SdkVerifyError("DLL probe missing IMAGE_FILE_DLL characteristic")
        if (exe_chars & 0x2000) != 0:
            raise SdkVerifyError("EXE probe unexpectedly has IMAGE_FILE_DLL characteristic")
        for label, dll_list in (("probe.exe", exe_dlls), ("probe.dll", dll_dlls)):
            for imp in dll_list:
                if FORBIDDEN_MSVC_DLL_RE.match(imp):
                    raise SdkVerifyError(f"forbidden MSVC runtime DLL {imp!r} imported by {label}")

        return {
            "exeVerified": True,
            "dllVerified": True,
            "pieVerified": False,
            "dsoVerified": False,
            "exeImports": sorted(exe_dlls),
            "dllImports": sorted(dll_dlls),
            "qemuExit": None,
        }


def _probe_link_and_inspect(
    *,
    sdk_dir: Path,
    manifest: dict[str, Any],
    expected: dict[str, Any],
    clang: str,
    lld: str,
    readelf: str,
    run_qemu: bool,
    qemu: str | None,
) -> dict[str, Any]:
    env = _sanitized_probe_env()
    sysroot = sdk_dir / manifest["sysroot"]
    triple = manifest["triple"]
    interpreter = manifest["interpreter"]
    lib_dirs = [sdk_dir / rel for rel in manifest["libraryRoots"]]
    gcc_dir = sysroot / "lib/gcc"
    crt_begin_s = gcc_dir / "crtbeginS.o"
    crt_end_s = gcc_dir / "crtendS.o"
    scrt1 = sysroot / "lib/Scrt1.o"
    crti = sysroot / "lib/crti.o"
    crtn = sysroot / "lib/crtn.o"
    runtime_o2 = sdk_dir / manifest["runtimeVariants"]["O2"]["path"]
    builtins_a = sdk_dir / manifest["builtins"]["path"]

    for req in (scrt1, crti, crtn, crt_begin_s, crt_end_s, runtime_o2, builtins_a):
        if not req.is_file():
            raise SdkVerifyError(f"probe prerequisite missing: {req}")

    with tempfile.TemporaryDirectory(prefix="agni sdk probe ") as td:
        work = Path(td)
        exe_src = work / "probe.c"
        exe_src.write_text(
            "#include <stddef.h>\n"
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "extern int agni_rt_os_random(unsigned char* out, size_t len);\n"
            "int main(void) {\n"
            "    unsigned char buf[8] = {0};\n"
            "    if (agni_rt_os_random(buf, sizeof(buf)) != 0) return 11;\n"
            "    return 42;\n"
            "}\n",
            encoding="utf-8",
        )
        dso_src = work / "probe_dso.c"
        dso_src.write_text(
            "int agni_sdk_probe_add(int a, int b) { return a + b; }\n",
            encoding="utf-8",
        )

        exe_obj = work / "probe.o"
        dso_obj = work / "probe_dso.o"
        exe_out = work / "probe"
        dso_out = work / "libprobe.so"

        compile_base = [
            clang,
            "--no-default-config",
            f"--target={triple}",
            f"--sysroot={sysroot}",
            "-O2",
            "-fPIC",
        ]
        _run([*compile_base, "-c", str(exe_src), "-o", str(exe_obj)], env=env)
        _run([*compile_base, "-c", str(dso_src), "-o", str(dso_obj)], env=env)

        lib_flags = [f"-L{d}" for d in lib_dirs]
        link_base = [
            clang,
            "--no-default-config",
            f"--target={triple}",
            f"--sysroot={sysroot}",
            f"--ld-path={lld}",
            "-nostdlib",
        ]

        # 1. Link AArch64 PIE executable with real runtime O2 + lazy builtins.a
        _run(
            [
                *link_base,
                "-pie",
                str(scrt1),
                str(crti),
                str(crt_begin_s),
                str(exe_obj),
                str(runtime_o2),
                str(builtins_a),
                *lib_flags,
                "-lgcc",
                "-lgcc_s",
                "-lc",
                str(crt_end_s),
                str(crtn),
                f"-Wl,-dynamic-linker,{interpreter}",
                "-Wl,--build-id",
                "-o",
                str(exe_out),
            ],
            env=env,
        )

        # 2. Link AArch64 shared library (-shared) with real runtime O2 (PIC TLS check!)
        _run(
            [
                *link_base,
                "-shared",
                str(crti),
                str(crt_begin_s),
                str(dso_obj),
                str(runtime_o2),
                str(builtins_a),
                *lib_flags,
                "-lgcc",
                "-lgcc_s",
                "-lc",
                str(crt_end_s),
                str(crtn),
                "-Wl,-soname,libprobe.so",
                "-o",
                str(dso_out),
            ],
            env=env,
        )

        machine_re = re.compile(rf"^\s*Machine:\s+{re.escape(expected['readelfMachine'])}\b", re.MULTILINE)
        exe_info = _readelf_output(readelf, exe_out, ["-h", "-l", "-d"], env)
        if not machine_re.search(exe_info):
            raise SdkVerifyError(f"PIE probe missing {expected['readelfMachine']} machine:\n{exe_info}")
        if f"[Requesting program interpreter: {interpreter}]" not in exe_info:
            raise SdkVerifyError(f"PIE probe missing expected interpreter {interpreter}:\n{exe_info}")
        for forbidden in FORBIDDEN_LINKER_SCRIPT_PREFIXES:
            if forbidden in exe_info:
                raise SdkVerifyError(f"host path {forbidden!r} leaked into PIE probe:\n{exe_info}")
        for line in exe_info.splitlines():
            if any(tag in line for tag in ("NEEDED", "SONAME", "RPATH", "RUNPATH", "program interpreter")):
                if WINDOWS_DRIVE_RE.search(line):
                    raise SdkVerifyError(f"Windows drive path leaked into PIE probe line: {line!r}")

        dso_info = _readelf_output(readelf, dso_out, ["-h", "-l", "-d"], env)
        if not machine_re.search(dso_info):
            raise SdkVerifyError(f"DSO probe missing {expected['readelfMachine']} machine:\n{dso_info}")
        if "INTERP" in dso_info or "program interpreter" in dso_info:
            raise SdkVerifyError(f"DSO probe must not contain PT_INTERP:\n{dso_info}")
        if "Library soname: [libprobe.so]" not in dso_info:
            raise SdkVerifyError(f"DSO probe missing expected SONAME libprobe.so:\n{dso_info}")
        for forbidden in FORBIDDEN_LINKER_SCRIPT_PREFIXES:
            if forbidden in dso_info:
                raise SdkVerifyError(f"host path {forbidden!r} leaked into DSO probe:\n{dso_info}")
        for line in dso_info.splitlines():
            if any(tag in line for tag in ("NEEDED", "SONAME", "RPATH", "RUNPATH", "program interpreter")):
                if WINDOWS_DRIVE_RE.search(line):
                    raise SdkVerifyError(f"Windows drive path leaked into DSO probe line: {line!r}")

        # Verify raw ELF header machine and dynamic section leaks directly too.
        exe_bytes = exe_out.read_bytes()
        dso_bytes = dso_out.read_bytes()
        exe_type, _ = _check_elf64_machine(exe_bytes, expected["elfMachineId"], "probe PIE")
        dso_type, _ = _check_elf64_machine(dso_bytes, expected["elfMachineId"], "probe DSO")
        if exe_type != 3 or dso_type != 3:
            raise SdkVerifyError(f"expected ET_DYN (3) for PIE and DSO, got {exe_type}, {dso_type}")
        _check_elf64_dynamic_leaks(exe_bytes, "probe PIE")
        _check_elf64_dynamic_leaks(dso_bytes, "probe DSO")

        exe_versions = _extract_symbol_versions(readelf, exe_out, env)
        dso_versions = _extract_symbol_versions(readelf, dso_out, env)
        glibc_floor = manifest.get("glibcFloor", "")
        _check_glibc_floor(exe_versions, glibc_floor, "probe PIE")
        _check_glibc_floor(dso_versions, glibc_floor, "probe DSO")

        qemu_exit: int | None = None
        if run_qemu:
            qemu_default = expected.get("qemuBin", "qemu-aarch64")
            qemu_bin = _find_tool(qemu, (qemu_default,) if qemu_default else ("qemu-aarch64",))
            qproc = subprocess.run(
                [qemu_bin, "-L", str(sysroot), str(exe_out)],
                env=env,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=30,
            )
            qemu_exit = qproc.returncode
            if qemu_exit != 42:
                raise SdkVerifyError(
                    f"QEMU probe exited {qemu_exit} (expected 42): stderr={qproc.stderr[:500]!r}"
                )

        return {
            "pieVerified": True,
            "dsoVerified": True,
            "interpreter": interpreter,
            "exeSymbolVersions": exe_versions,
            "dsoSymbolVersions": dso_versions,
            "qemuExit": qemu_exit,
        }


def verify_sdk(
    sdk_dir: Path,
    *,
    clang: str | None = None,
    lld: str | None = None,
    readelf: str | None = None,
    ar: str | None = None,
    run_probe: bool = True,
    run_qemu: bool = False,
    qemu: str | None = None,
) -> dict[str, Any]:
    sdk_dir = Path(sdk_dir).resolve()
    files = _scan_sdk_tree(sdk_dir)
    if "target-sdk.json" not in files:
        raise SdkVerifyError(f"missing target-sdk.json in {sdk_dir}")
    manifest = _loads_strict(files["target-sdk.json"])
    expected = _validate_manifest(manifest, sdk_dir, files)
    _verify_inventory(manifest, sdk_dir, files)
    is_coff = expected["format"] == "coff"
    if is_coff:
        _verify_coff_and_directives(manifest, sdk_dir, files, expected)
    else:
        _verify_elf_and_scripts(manifest, sdk_dir, files, expected)

    probe_result: dict[str, Any] = {"pieVerified": False, "dsoVerified": False, "qemuExit": None}
    if run_probe:
        clang_bin = _find_tool(clang, ("clang-23", "clang"))
        lld_bin = _find_tool(lld, ("ld.lld-23", "ld.lld"))
        if is_coff:
            probe_result = _probe_link_and_inspect_coff(
                sdk_dir=sdk_dir,
                manifest=manifest,
                expected=expected,
                clang=clang_bin,
                lld=lld_bin,
            )
        else:
            readelf_bin = _find_tool(
                readelf,
                ("llvm-readelf-23", "llvm-readelf", "llvm-readobj-23", "llvm-readobj"),
            )
            probe_result = _probe_link_and_inspect(
                sdk_dir=sdk_dir,
                manifest=manifest,
                expected=expected,
                clang=clang_bin,
                lld=lld_bin,
                readelf=readelf_bin,
                run_qemu=run_qemu,
                qemu=qemu,
            )

    return {
        "ok": True,
        "schema": manifest["schema"],
        "profile": manifest["profile"],
        "triple": manifest["triple"],
        "glibcFloor": manifest.get("glibcFloor", ""),
        "runtimeAbi": manifest["runtimeAbi"],
        "fileCount": len(files),
        "probe": probe_result,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk_dir", type=Path, help="Path to target SDK directory")
    parser.add_argument("--clang", default="", help="Path/name of clang driver")
    parser.add_argument("--lld", default="", help="Path/name of ld.lld linker")
    parser.add_argument("--readelf", default="", help="Path/name of llvm-readelf or llvm-readobj")
    parser.add_argument("--ar", default="", help="Path/name of llvm-ar")
    parser.add_argument("--run-probe", action="store_true", help="Run format-specific link probe (default)")
    parser.add_argument("--no-probe", action="store_true", help="Skip probe link check")
    parser.add_argument("--qemu", action="store_true", help="Execute ELF PIE probe under qemu")
    parser.add_argument("--qemu-bin", default="", help="Explicit path to qemu binary")
    parser.add_argument("--format", choices=("text", "json"), default="text")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        report = verify_sdk(
            args.sdk_dir,
            clang=args.clang or None,
            lld=args.lld or None,
            readelf=args.readelf or None,
            ar=args.ar or None,
            run_probe=not args.no_probe,
            run_qemu=args.qemu,
            qemu=args.qemu_bin or None,
        )
    except (SdkVerifyError, OSError, ValueError, subprocess.SubprocessError) as exc:
        if args.format == "json":
            print(json.dumps({"ok": False, "error": str(exc)}, indent=2, sort_keys=True))
        else:
            sys.stderr.write(f"verify_target_sdk: error: {exc}\n")
        return 1
    if args.format == "json":
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        probe = report["probe"]
        if "exeVerified" in probe:
            print(
                f"verify_target_sdk: OK {report['profile']} ({report['triple']}) "
                f"schema={report['schema']} files={report['fileCount']} "
                f"exe={probe['exeVerified']} dll={probe['dllVerified']}"
            )
        else:
            print(
                f"verify_target_sdk: OK {report['profile']} ({report['triple']}) "
                f"files={report['fileCount']} pie={probe['pieVerified']} dso={probe['dsoVerified']} "
                f"qemuExit={probe['qemuExit']}"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())
