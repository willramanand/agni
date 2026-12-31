"""Standalone verifier for relocatable target SDKs (schema=1).

Validates:
  - Strict JSON parsing (rejects duplicate keys) for target-sdk.json and files.json
  - Required schema=1 fields, profile/triple/abi/libc/machine/runtimeAbi=1
  - Zero symlinks/reparse points, zero traversal/absolute paths, zero Windows-invalid
    filenames, zero case-folding collisions
  - Exact 1:1 files.json SHA-256 and byte-size inventory match
  - ELF64 LSB EM_AARCH64 verification on runtime variants, builtins.a members, and CRT objects
  - No host absolute paths leaked in glibc/libgcc linker scripts
  - Real probe link of BOTH an AArch64 PIE executable AND an AArch64 shared library (-shared)
    using --no-default-config --target=... --sysroot=... --ld-path=..., checked with
    llvm-readelf (or llvm-readobj --elf-output-style=GNU) and optionally qemu-aarch64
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
EXPECTED_RUNTIME_ABI = 1

PROFILE_EXPECTATIONS: dict[str, dict[str, Any]] = {
    "linux-arm64": {
        "triple": "aarch64-unknown-linux-gnu",
        "abi": "aapcs64",
        "libc": "glibc",
        "objectFormat": "elf64-littleaarch64",
        "machine": "EM_AARCH64",
        "elfMachineId": 183,
        "interpreter": "/lib/ld-linux-aarch64.so.1",
        "readelfMachine": "AArch64",
    },
}

REQUIRED_RUNTIME_VARIANTS = ("O0", "O0_TRACE", "O2", "O2_TRACE")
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
    "/usr/lib/x86_64-linux-gnu/",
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

    if manifest["schema"] != EXPECTED_SCHEMA or type(manifest["schema"]) is not int:
        raise SdkVerifyError(f"unsupported target-sdk.json schema: {manifest['schema']!r}")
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
    for field in ("triple", "abi", "libc", "objectFormat", "machine", "interpreter"):
        if manifest[field] != expected[field]:
            raise SdkVerifyError(
                f"target-sdk.json {field} mismatch: got {manifest[field]!r}, expected {expected[field]!r}"
            )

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
    if inv.get("schema") != EXPECTED_SCHEMA or type(inv.get("schema")) is not int:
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

        # Verify raw ELF header machine directly too.
        exe_type, _ = _check_elf64_machine(exe_out.read_bytes(), expected["elfMachineId"], "probe PIE")
        dso_type, _ = _check_elf64_machine(dso_out.read_bytes(), expected["elfMachineId"], "probe DSO")
        if exe_type != 3 or dso_type != 3:
            raise SdkVerifyError(f"expected ET_DYN (3) for PIE and DSO, got {exe_type}, {dso_type}")

        qemu_exit: int | None = None
        if run_qemu:
            qemu_bin = _find_tool(qemu, ("qemu-aarch64",))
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
    _verify_elf_and_scripts(manifest, sdk_dir, files, expected)

    probe_result: dict[str, Any] = {"pieVerified": False, "dsoVerified": False, "qemuExit": None}
    if run_probe:
        clang_bin = _find_tool(clang, ("clang-23", "clang"))
        lld_bin = _find_tool(lld, ("ld.lld-23", "ld.lld"))
        readelf_bin = _find_tool(readelf, ("llvm-readelf-23", "llvm-readelf", "llvm-readobj-23", "llvm-readobj"))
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
        "profile": manifest["profile"],
        "triple": manifest["triple"],
        "glibcFloor": manifest["glibcFloor"],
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
    parser.add_argument("--no-probe", action="store_true", help="Skip probe link check")
    parser.add_argument("--qemu", action="store_true", help="Execute PIE probe under qemu-aarch64")
    parser.add_argument("--qemu-bin", default="", help="Explicit path to qemu-aarch64")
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
        print(
            f"verify_target_sdk: OK {report['profile']} ({report['triple']}) "
            f"files={report['fileCount']} pie={probe['pieVerified']} dso={probe['dsoVerified']} "
            f"qemuExit={probe['qemuExit']}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
