#!/usr/bin/env python3
"""Android ELF shared-library and static-archive auditor using LLVM tools.

Invokes llvm-readelf, llvm-nm, and llvm-ar via argv (no shell) with a sanitized
environment, validates Android NDK ELF/archive invariants, and emits a deterministic
versioned artifact manifest JSON.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any

MANIFEST_SCHEMA_VERSION = 1
MIN_PT_LOAD_ALIGN = 16384

ABI_MACHINE_MAP = {
    "arm64-v8a": ("EM_AARCH64", 183, "AArch64"),
    "arm64": ("EM_AARCH64", 183, "AArch64"),
    "aarch64": ("EM_AARCH64", 183, "AArch64"),
    "x86_64": ("EM_X86_64", 62, "Advanced Micro Devices X86-64"),
    "x64": ("EM_X86_64", 62, "Advanced Micro Devices X86-64"),
}

DEFAULT_ALLOWED_NDK_NEEDED = frozenset({
    "libc.so",
    "libm.so",
    "libdl.so",
    "liblog.so",
    "libandroid.so",
    "libvulkan.so",
    "libjnigraphics.so",
    "libEGL.so",
    "libGLESv1_CM.so",
    "libGLESv2.so",
    "libGLESv3.so",
    "libOpenSLES.so",
    "libaaudio.so",
    "libcamera2ndk.so",
    "libmediandk.so",
    "libneuralnetworks.so",
    "libz.so",
    "libamidi.so",
    "libbinder_ndk.so",
    "libnativewindow.so",
    "libnativehelper.so",
    "libsync.so",
})

FORBIDDEN_CRT_NAMES = frozenset({
    "crt1.o",
    "scrt1.o",
    "rcrt1.o",
    "gcrt1.o",
    "mcrt1.o",
    "crti.o",
    "crtn.o",
    "crtbegin.o",
    "crtend.o",
    "crtbegins.o",
    "crtends.o",
    "crtbegint.o",
    "crtendt.o",
    "crtbegin_so.o",
    "crtend_so.o",
    "crtbegin_dynamic.o",
    "crtbegin_static.o",
    "crtend_android.o",
})

FORBIDDEN_GLIBC_NEEDED_PATTERNS = (
    "libc.so.6",
    "ld-linux",
    "libstdc++.so",
    "libpthread.so",
    "librt.so",
    "libresolv.so",
    "libgcc_s.so",
    "glibc",
)

FORBIDDEN_GLIBC_SYMBOLS = frozenset({
    "__libc_start_main",
    "__errno_location",
    "__xstat",
    "__lxstat",
    "__fxstat",
    "__xstat64",
    "__lxstat64",
    "__fxstat64",
    "__isoc99_scanf",
    "__isoc99_sscanf",
    "__isoc99_fscanf",
    "__gnu_strerror_r",
    "__register_frame_info",
    "__deregister_frame_info",
})

SANITIZED_UNSET_ENV = (
    "LD_LIBRARY_PATH",
    "LD_PRELOAD",
    "LIBRARY_PATH",
    "CPATH",
    "C_INCLUDE_PATH",
    "CPLUS_INCLUDE_PATH",
    "INCLUDE",
    "LIB",
    "LIBPATH",
    "PKG_CONFIG_PATH",
    "PKG_CONFIG_LIBDIR",
)

AR_MAGIC = b"!<arch>\n"
THIN_AR_MAGIC = b"!<thin>\n"
ELF_MAGIC = b"\x7fELF"
BITCODE_MAGICS = (b"BC\xc0\xde", b"\xde\xc0\x17\x0b")


def sanitized_env() -> dict[str, str]:
    env = dict(os.environ)
    for key in list(env.keys()):
        upper = key.upper()
        if upper in SANITIZED_UNSET_ENV or upper.startswith("PKG_CONFIG_"):
            env.pop(key, None)
    return env


def run_tool(argv: list[str], binary: bool = False) -> subprocess.CompletedProcess[Any]:
    return subprocess.run(
        argv,
        shell=False,
        check=False,
        capture_output=True,
        env=sanitized_env(),
        text=not binary,
        encoding=None if binary else "utf-8",
        errors=None if binary else "replace",
        timeout=60,
    )


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def resolve_tool(explicit: str | None, tool_name: str, ndk_root: Path | None) -> str:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return str(p)
        raise FileNotFoundError(f"explicit tool not found: {explicit}")

    exe_names = [f"{tool_name}.exe", tool_name] if os.name == "nt" else [tool_name]
    search_dirs: list[Path] = []
    if ndk_root:
        prebuilt = ndk_root / "toolchains" / "llvm" / "prebuilt"
        if prebuilt.is_dir():
            for child in sorted(prebuilt.iterdir()):
                bin_dir = child / "bin"
                if bin_dir.is_dir():
                    search_dirs.append(bin_dir)
    for d in search_dirs:
        for exe in exe_names:
            cand = d / exe
            if cand.is_file():
                return str(cand)

    import shutil
    for exe in exe_names:
        found = shutil.which(exe)
        if found:
            return found
    raise FileNotFoundError(f"required LLVM tool '{tool_name}' not found (pass --{tool_name} or --ndk-root)")


def parse_load_list_file(value: str | None) -> set[str]:
    if not value:
        return set()
    p = Path(value)
    if p.is_file():
        items: set[str] = set()
        for line in p.read_text(encoding="utf-8").splitlines():
            clean = line.split("#", 1)[0].strip()
            if clean:
                items.add(clean)
        return items
    return {item.strip() for item in value.split(",") if item.strip()}


def read_elf_header_binary(data: bytes) -> dict[str, Any]:
    if len(data) < 64 or data[:4] != ELF_MAGIC:
        return {"is_elf": False}
    ei_class = data[4]
    ei_data = data[5]
    if ei_class != 2 or ei_data != 1:
        return {"is_elf": True, "class": ei_class, "data": ei_data}
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    return {
        "is_elf": True,
        "class": ei_class,
        "data": ei_data,
        "e_type": e_type,
        "e_machine": e_machine,
    }


def parse_readelf_header(output: str) -> dict[str, Any]:
    info: dict[str, Any] = {}
    for raw in output.splitlines():
        line = raw.strip()
        if line.startswith("Class:"):
            info["class"] = line.split(":", 1)[1].strip()
        elif line.startswith("Data:"):
            info["data"] = line.split(":", 1)[1].strip()
        elif line.startswith("Type:"):
            info["type"] = line.split(":", 1)[1].strip()
        elif line.startswith("Machine:"):
            info["machine"] = line.split(":", 1)[1].strip()
    return info


def parse_program_headers(output: str) -> tuple[bool, str | None, list[dict[str, Any]]]:
    has_interp = False
    interp_path: str | None = None
    loads: list[dict[str, Any]] = []
    lines = output.splitlines()
    for i, raw in enumerate(lines):
        line = raw.strip()
        if line.startswith("INTERP "):
            has_interp = True
            if i + 1 < len(lines):
                m = re.search(r"\[Requesting program interpreter:\s*([^\]]+)\]", lines[i + 1])
                if m:
                    interp_path = m.group(1).strip()
        elif line.startswith("LOAD "):
            parts = line.split()
            # 32-bit/64-bit llvm-readelf -lW prints single line:
            # LOAD Offset VirtAddr PhysAddr FileSiz MemSiz Flg Align
            if len(parts) >= 7:
                try:
                    offset = int(parts[1], 16)
                    vaddr = int(parts[2], 16)
                    filesz = int(parts[4], 16)
                    memsz = int(parts[5], 16)
                    align = int(parts[-1], 16)
                    loads.append({
                        "offset": offset,
                        "vaddr": vaddr,
                        "filesz": filesz,
                        "memsz": memsz,
                        "align": align,
                    })
                except ValueError:
                    loads.append({"raw": line, "align": 0, "offset": 0, "vaddr": 0})
    return has_interp, interp_path, loads


def parse_dynamic_section(output: str) -> dict[str, Any]:
    needed: list[str] = []
    soname: str | None = None
    rpaths: list[str] = []
    runpaths: list[str] = []
    has_textrel = False
    has_bind_now = False
    for raw in output.splitlines():
        m_needed = re.search(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]*)\]", raw)
        if m_needed:
            needed.append(m_needed.group(1))
            continue
        m_soname = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]*)\]", raw)
        if m_soname:
            soname = m_soname.group(1)
            continue
        m_rpath = re.search(r"\(RPATH\)\s+Library rpath:\s+\[([^\]]*)\]", raw)
        if m_rpath:
            rpaths.append(m_rpath.group(1))
            continue
        m_runpath = re.search(r"\(RUNPATH\)\s+Library runpath:\s+\[([^\]]*)\]", raw)
        if m_runpath:
            runpaths.append(m_runpath.group(1))
            continue
        if "(TEXTREL)" in raw:
            has_textrel = True
        if "(FLAGS)" in raw and "TEXTREL" in raw:
            has_textrel = True
        if "(FLAGS)" in raw and "BIND_NOW" in raw:
            has_bind_now = True
        if "(BIND_NOW)" in raw:
            has_bind_now = True
    return {
        "needed": needed,
        "soname": soname,
        "rpaths": rpaths,
        "runpaths": runpaths,
        "has_textrel": has_textrel,
        "has_bind_now": has_bind_now,
    }


def parse_notes(output: str) -> dict[str, Any]:
    build_id: str | None = None
    android_api: int | None = None
    ndk_version: str | None = None
    ndk_build: str | None = None
    lines = output.splitlines()
    for i, raw in enumerate(lines):
        m_bid = re.search(r"Build ID:\s*([0-9a-fA-F]+)", raw)
        if m_bid:
            build_id = m_bid.group(1).lower()
        if "NT_ANDROID_TYPE_IDENT" in raw or ("Android" in raw and "0x00000001" in raw):
            window = "\n".join(lines[i : i + 6])
            m_api = re.search(r"ABI version:\s*(\d+)", window)
            if m_api:
                android_api = int(m_api.group(1))
            m_ver = re.search(r"NDK version:\s*([^\s,]+)", window)
            if m_ver:
                ndk_version = m_ver.group(1)
            # NDK r30 / llvm-readelf outputs raw hex: u32 api, char[64] ndk_ver, char[64] ndk_build.
            m_hex = re.search(r"description data:\s*([0-9a-fA-F\s]+)", window)
            if m_hex and android_api is None:
                hex_tokens = [tok for tok in m_hex.group(1).split() if len(tok) == 2]
                if len(hex_tokens) >= 4:
                    note_bytes = bytes(int(tok, 16) for tok in hex_tokens)
                    android_api = struct.unpack_from("<I", note_bytes, 0)[0]
                    if len(note_bytes) >= 68 and ndk_version is None:
                        ver_raw = note_bytes[4:68].split(b"\0", 1)[0].decode("ascii", errors="ignore").strip()
                        if ver_raw:
                            ndk_version = ver_raw
                    if len(note_bytes) >= 132:
                        bld_raw = note_bytes[68:132].split(b"\0", 1)[0].decode("ascii", errors="ignore").strip()
                        if bld_raw:
                            ndk_build = bld_raw
        else:
            m_api = re.search(r"ABI version:\s*(\d+)", raw)
            if m_api and android_api is None:
                android_api = int(m_api.group(1))
            m_ver = re.search(r"NDK version:\s*([^\s,]+)", raw)
            if m_ver and ndk_version is None:
                ndk_version = m_ver.group(1)
    return {
        "build_id": build_id,
        "android_api": android_api,
        "ndk_version": ndk_version,
        "ndk_build": ndk_build,
    }


def parse_sections(output: str) -> dict[str, bool]:
    has_symtab = False
    has_debug = False
    for raw in output.splitlines():
        if re.search(r"\s\.symtab\s", raw):
            has_symtab = True
        if re.search(r"\s\.debug_", raw):
            has_debug = True
    return {"has_symtab": has_symtab, "has_debug": has_debug}


def parse_version_symbols(output: str) -> list[str]:
    glibc_hits: list[str] = []
    for raw in output.splitlines():
        if "GLIBC_" in raw:
            glibc_hits.append(raw.strip())
    return glibc_hits


def parse_nm_symbols(output: str) -> list[str]:
    """Parses `llvm-nm --format=posix` output: `<name> <type> [<addr> [<size>]]`."""
    syms: list[str] = []
    for raw in output.splitlines():
        line = raw.strip()
        if not line or line.endswith(":"):
            continue
        parts = line.split()
        if len(parts) >= 2 and len(parts[1]) == 1 and parts[1].isalpha():
            syms.append(parts[0])
    return sorted(set(syms))


def parse_archive_members_binary(data: bytes) -> tuple[bool, bool, list[dict[str, Any]], str | None]:
    """Parses GNU/BSD !<arch> directly to detect index, long names, nested archives, COFF/ELF/bitcode."""
    if data.startswith(THIN_AR_MAGIC):
        return False, False, [], "thin archive (!<thin>) is not self-contained and is rejected"
    if not data.startswith(AR_MAGIC):
        return False, False, [], "missing !<arch>\\n magic"
    has_index = False
    long_names = b""
    members: list[dict[str, Any]] = []
    cursor = len(AR_MAGIC)
    total = len(data)
    while cursor < total:
        if total - cursor < 60:
            return has_index, False, members, f"truncated archive header at offset {cursor}"
        hdr = data[cursor : cursor + 60]
        if hdr[58:60] != b"`\n":
            return has_index, False, members, f"corrupt archive header terminator at offset {cursor}"
        raw_name = hdr[0:16].decode("latin1").rstrip(" ")
        size_text = hdr[48:58].decode("latin1").strip()
        try:
            size = int(size_text)
        except ValueError:
            return has_index, False, members, f"invalid archive member size '{size_text}'"
        start = cursor + 60
        if start + size > total:
            return has_index, False, members, f"truncated archive member payload at offset {start}"
        payload = data[start : start + size]
        if raw_name in ("/", "/SYM64/"):
            has_index = True
        elif raw_name == "//":
            long_names = payload
        else:
            if raw_name.startswith("/") and len(raw_name) > 1:
                try:
                    off = int(raw_name[1:])
                    end = long_names.find(b"\n", off)
                    if end == -1:
                        end = len(long_names)
                    name = long_names[off:end].decode("utf-8", errors="replace").rstrip("/")
                except ValueError:
                    name = raw_name
            elif raw_name.startswith("#1/"):
                try:
                    nlen = int(raw_name[3:])
                    name = payload[:nlen].split(b"\0", 1)[0].decode("utf-8", errors="replace")
                    payload = payload[nlen:]
                except ValueError:
                    name = raw_name
            else:
                name = raw_name.rstrip("/")

            is_nested = payload.startswith(AR_MAGIC) or payload.startswith(THIN_AR_MAGIC)
            is_bitcode = any(payload.startswith(m) for m in BITCODE_MAGICS)
            elf_hdr = read_elf_header_binary(payload)
            is_coff = False
            coff_machine = 0
            if not elf_hdr.get("is_elf") and not is_nested and not is_bitcode and len(payload) >= 20:
                mach, nsec = struct.unpack_from("<HH", payload, 0)
                if mach in (0x8664, 0xAA64, 0x014C) and nsec != 0xFFFF:
                    is_coff = True
                    coff_machine = mach
            members.append({
                "name": name,
                "size": len(payload),
                "is_nested_archive": is_nested,
                "is_bitcode": is_bitcode,
                "is_coff": is_coff,
                "coff_machine": coff_machine,
                "elf": elf_hdr,
            })
        padded = size + (size & 1)
        cursor = start + padded
    return has_index, True, members, None


def audit_shared_library(
    path: Path,
    abi: str,
    tools: dict[str, str],
    expected_soname: str | None,
    expected_build_id: str | None,
    expected_api: int | None,
    max_api: int | None,
    require_android_note: bool,
    allowed_needed: set[str],
    allowed_exports: set[str] | None,
    required_exports: set[str],
    require_stripped: bool,
    unstripped_path: Path | None,
    search_dirs: list[Path],
    visited: set[Path],
    check_closure: bool,
) -> dict[str, Any]:
    findings: list[dict[str, str]] = []
    checks_passed: list[str] = []

    def fail(code: str, msg: str) -> None:
        findings.append({"code": code, "message": msg})

    if abi not in ABI_MACHINE_MAP:
        raise ValueError(f"unsupported ABI '{abi}' (expected one of {sorted(ABI_MACHINE_MAP.keys())})")
    exp_mach_sym, exp_mach_id, exp_mach_name = ABI_MACHINE_MAP[abi]

    if not path.is_file():
        fail("missing_file", f"shared library does not exist: {path}")
        return {
            "path": str(path),
            "ok": False,
            "findings": findings,
            "checks_passed": checks_passed,
        }

    canon = path.resolve()
    visited.add(canon)
    raw_bytes = path.read_bytes()
    elf_bin = read_elf_header_binary(raw_bytes)
    if not elf_bin.get("is_elf"):
        fail("not_elf", f"{path.name} is not an ELF binary")
        return {
            "path": str(path),
            "sha256": sha256_file(path),
            "size_bytes": len(raw_bytes),
            "ok": False,
            "findings": findings,
            "checks_passed": checks_passed,
        }

    readelf = tools["llvm-readelf"]
    nm = tools["llvm-nm"]

    r_hdr = run_tool([readelf, "-h", str(path)])
    if r_hdr.returncode != 0:
        fail("readelf_failed", f"llvm-readelf -h failed: {r_hdr.stderr.strip()}")
    hdr = parse_readelf_header(r_hdr.stdout)

    if elf_bin.get("class") == 2 and hdr.get("class") == "ELF64":
        checks_passed.append("elf64")
    else:
        fail("elf_class", f"expected ELF64, got {hdr.get('class', elf_bin.get('class'))}")

    if elf_bin.get("data") == 1:
        checks_passed.append("little_endian")
    else:
        fail("elf_endian", f"expected little-endian ELF, got EI_DATA={elf_bin.get('data')}")

    if elf_bin.get("e_machine") == exp_mach_id:
        checks_passed.append("machine_match")
    else:
        fail("machine_mismatch", f"expected {exp_mach_sym} ({exp_mach_id}), got e_machine={elf_bin.get('e_machine')} ({hdr.get('machine', '?')})")

    if elf_bin.get("e_type") == 3 and hdr.get("type", "").startswith("DYN"):
        checks_passed.append("et_dyn")
    else:
        fail("elf_type", f"expected ET_DYN shared object, got e_type={elf_bin.get('e_type')} ({hdr.get('type', '?')})")

    r_ph = run_tool([readelf, "-lW", str(path)])
    has_interp, interp_path, loads = parse_program_headers(r_ph.stdout if r_ph.returncode == 0 else "")
    if has_interp:
        fail("pt_interp_forbidden", f"shared library contains forbidden PT_INTERP ({interp_path or 'unknown'})")
    else:
        checks_passed.append("no_pt_interp")

    if not loads:
        fail("no_pt_load", "shared library has no PT_LOAD segments")
    else:
        bad_align = []
        min_align = None
        for idx, seg in enumerate(loads):
            align = seg.get("align", 0)
            offset = seg.get("offset", 0)
            vaddr = seg.get("vaddr", 0)
            if min_align is None or align < min_align:
                min_align = align
            is_pow2 = align > 0 and (align & (align - 1)) == 0
            if align < MIN_PT_LOAD_ALIGN or not is_pow2 or (offset % align != vaddr % align):
                bad_align.append(f"seg[{idx}] align=0x{align:x} off=0x{offset:x} vaddr=0x{vaddr:x}")
        if bad_align:
            fail("pt_load_alignment", f"PT_LOAD segments fail 16 KB alignment: {'; '.join(bad_align)}")
        else:
            checks_passed.append("pt_load_16kb_aligned")

    r_dyn = run_tool([readelf, "-d", str(path)])
    dyn = parse_dynamic_section(r_dyn.stdout if r_dyn.returncode == 0 else "")
    if dyn["has_textrel"]:
        fail("dt_textrel_forbidden", "shared library contains forbidden DT_TEXTREL")
    else:
        checks_passed.append("no_dt_textrel")

    if dyn["rpaths"] or dyn["runpaths"]:
        fail("rpath_forbidden", f"shared library contains host RPATH/RUNPATH: rpath={dyn['rpaths']} runpath={dyn['runpaths']}")
    else:
        checks_passed.append("no_host_rpath")

    soname = dyn["soname"]
    if not soname:
        fail("missing_soname", "shared library is missing DT_SONAME")
    elif "/" in soname or "\\" in soname:
        fail("invalid_soname", f"DT_SONAME must be a bare filename, got '{soname}'")
    elif expected_soname and soname != expected_soname:
        fail("soname_mismatch", f"DT_SONAME mismatch: got '{soname}', expected '{expected_soname}'")
    else:
        checks_passed.append("soname_ok")

    r_notes = run_tool([readelf, "-n", str(path)])
    notes = parse_notes(r_notes.stdout if r_notes.returncode == 0 else "")
    build_id = notes["build_id"]
    if not build_id:
        fail("missing_build_id", "shared library is missing NT_GNU_BUILD_ID")
    elif expected_build_id and build_id != expected_build_id.lower():
        fail("build_id_mismatch", f"Build ID mismatch: got '{build_id}', expected '{expected_build_id.lower()}'")
    else:
        checks_passed.append("build_id_ok")

    android_api = notes["android_api"]
    if require_android_note and android_api is None:
        fail("missing_android_note", "missing .note.android.ident (possible GNU/Linux ELF masquerading as Android)")
    elif android_api is not None:
        if expected_api is not None and android_api != expected_api:
            fail("android_api_mismatch", f"Android note API level {android_api} != expected {expected_api}")
        elif max_api is not None and android_api > max_api:
            fail("android_api_too_new", f"Android note API level {android_api} > max allowed {max_api}")
        else:
            checks_passed.append("android_note_api_ok")

    r_ver = run_tool([readelf, "-V", str(path)])
    glibc_vers = parse_version_symbols(r_ver.stdout if r_ver.returncode == 0 else "")
    if glibc_vers:
        fail("glibc_version_symbols", f"forbidden GLIBC version symbol(s) detected: {glibc_vers[:5]}")
    else:
        checks_passed.append("no_glibc_versions")

    r_dyn_syms = run_tool([nm, "--defined-only", "--extern-only", "--dynamic", "--format=posix", str(path)])
    exports = parse_nm_symbols(r_dyn_syms.stdout if r_dyn_syms.returncode == 0 else "")
    r_undef = run_tool([nm, "--undefined-only", "--dynamic", "--format=posix", str(path)])
    undef_syms = parse_nm_symbols(r_undef.stdout if r_undef.returncode == 0 else "")
    bad_undef = sorted(s for s in undef_syms if s in FORBIDDEN_GLIBC_SYMBOLS or "@GLIBC_" in s or "GLIBC_" in s)
    if bad_undef:
        fail("glibc_undefined_symbols", f"forbidden GLIBC undefined symbol(s): {bad_undef[:10]}")
    else:
        checks_passed.append("no_glibc_undef_syms")

    export_bases = {s.split("@@", 1)[0].split("@", 1)[0] for s in exports}
    if allowed_exports is not None:
        extra_exports = sorted(s for s in export_bases if s not in allowed_exports)
        if extra_exports:
            fail("unapproved_exports", f"unapproved exported symbol(s): {extra_exports}")
        else:
            checks_passed.append("approved_exports_only")
    if required_exports:
        missing_exports = sorted(s for s in required_exports if s not in export_bases)
        if missing_exports:
            fail("missing_exports", f"missing required exported symbol(s): {missing_exports}")
        else:
            checks_passed.append("required_exports_present")

    needed_bad = []
    non_platform_needed: list[str] = []
    for lib in dyn["needed"]:
        low = lib.lower()
        if any(pat in low for pat in FORBIDDEN_GLIBC_NEEDED_PATTERNS):
            needed_bad.append(f"{lib} (glibc/host)")
        elif "/" in lib or "\\" in lib or low.endswith(".dll") or low.endswith(".lib"):
            needed_bad.append(f"{lib} (host/path)")
        elif lib not in allowed_needed:
            if check_closure and search_dirs:
                non_platform_needed.append(lib)
            else:
                needed_bad.append(f"{lib} (not in allowed DT_NEEDED)")
    if needed_bad:
        fail("disallowed_dt_needed", f"disallowed DT_NEEDED entries: {needed_bad}")
    else:
        checks_passed.append("dt_needed_ok")

    r_sec = run_tool([readelf, "-SW", str(path)])
    sec_info = parse_sections(r_sec.stdout if r_sec.returncode == 0 else "")
    is_stripped = not sec_info["has_symtab"] and not sec_info["has_debug"]
    if require_stripped and not is_stripped:
        fail("not_stripped", f"packaged DSO still contains .symtab={sec_info['has_symtab']} or .debug_*={sec_info['has_debug']}")
    elif require_stripped:
        checks_passed.append("stripped_ok")

    unstripped_sha: str | None = None
    unstripped_bid: str | None = None
    if unstripped_path is not None:
        if not unstripped_path.is_file():
            fail("missing_unstripped", f"unstripped symbols file missing: {unstripped_path}")
        elif unstripped_path.resolve() == canon:
            fail("symbols_not_separate", "unstripped symbols path must be separate from packaged stripped DSO")
        else:
            unstripped_sha = sha256_file(unstripped_path)
            r_un = run_tool([readelf, "-n", str(unstripped_path)])
            un_notes = parse_notes(r_un.stdout if r_un.returncode == 0 else "")
            unstripped_bid = un_notes["build_id"]
            if not unstripped_bid or not build_id or unstripped_bid != build_id:
                fail("unstripped_build_id_mismatch", f"unstripped build_id ({unstripped_bid}) != stripped build_id ({build_id})")
            else:
                checks_passed.append("unstripped_build_id_match")

    closure_reports: list[dict[str, Any]] = []
    if check_closure and non_platform_needed:
        for dep_name in sorted(non_platform_needed):
            found_dep: Path | None = None
            for d in search_dirs:
                cand = d / dep_name
                if cand.is_file():
                    found_dep = cand
                    break
            if found_dep is None:
                fail("unresolved_transitive_dep", f"transitive DT_NEEDED '{dep_name}' not found in search dirs")
                continue
            dep_canon = found_dep.resolve()
            if dep_canon in visited:
                closure_reports.append({"name": dep_name, "path": str(found_dep), "cycle_or_reused": True, "ok": True})
                continue
            dep_report = audit_shared_library(
                path=found_dep,
                abi=abi,
                tools=tools,
                expected_soname=dep_name,
                expected_build_id=None,
                expected_api=None,
                max_api=max_api if max_api is not None else expected_api,
                require_android_note=require_android_note,
                allowed_needed=allowed_needed,
                allowed_exports=None,
                required_exports=set(),
                require_stripped=False,
                unstripped_path=None,
                search_dirs=search_dirs,
                visited=visited,
                check_closure=True,
            )
            closure_reports.append(dep_report)
            if not dep_report["ok"]:
                fail("transitive_dep_failed", f"transitive dependency '{dep_name}' failed audit")
        if not any(f["code"] in ("unresolved_transitive_dep", "transitive_dep_failed") for f in findings):
            checks_passed.append("transitive_closure_ok")

    return {
        "schema": MANIFEST_SCHEMA_VERSION,
        "kind": "shared",
        "path": str(path),
        "filename": path.name,
        "sha256": sha256_file(path),
        "size_bytes": len(raw_bytes),
        "abi": abi,
        "machine": exp_mach_sym,
        "machine_name": exp_mach_name,
        "elf_class": hdr.get("class", ""),
        "elf_type": "ET_DYN" if elf_bin.get("e_type") == 3 else str(elf_bin.get("e_type")),
        "api_level": android_api,
        "ndk_version": notes["ndk_version"],
        "soname": soname,
        "build_id": build_id,
        "pt_load_min_align": min(seg.get("align", 0) for seg in loads) if loads else 0,
        "pt_load_count": len(loads),
        "dt_needed": sorted(dyn["needed"]),
        "exports": exports,
        "stripped": is_stripped,
        "unstripped_path": str(unstripped_path) if unstripped_path else None,
        "unstripped_sha256": unstripped_sha,
        "unstripped_build_id": unstripped_bid,
        "transitive_closure": closure_reports,
        "checks_passed": sorted(set(checks_passed)),
        "findings": findings,
        "ok": len(findings) == 0,
    }


def audit_static_archive(
    path: Path,
    abi: str,
    tools: dict[str, str],
    allowed_exports: set[str] | None,
    required_exports: set[str],
    header_path: Path | None,
    abi_symbol: str | None,
    allow_bitcode: bool,
) -> dict[str, Any]:
    findings: list[dict[str, str]] = []
    checks_passed: list[str] = []

    def fail(code: str, msg: str) -> None:
        findings.append({"code": code, "message": msg})

    if abi not in ABI_MACHINE_MAP:
        raise ValueError(f"unsupported ABI '{abi}' (expected one of {sorted(ABI_MACHINE_MAP.keys())})")
    exp_mach_sym, exp_mach_id, exp_mach_name = ABI_MACHINE_MAP[abi]

    if not path.is_file():
        fail("missing_file", f"static archive does not exist: {path}")
        return {"schema": MANIFEST_SCHEMA_VERSION, "kind": "static", "path": str(path), "ok": False, "findings": findings, "checks_passed": checks_passed}

    raw_bytes = path.read_bytes()
    has_index, valid_ar, members, parse_err = parse_archive_members_binary(raw_bytes)
    if not valid_ar:
        fail("invalid_archive", parse_err or "invalid archive format")
        return {
            "schema": MANIFEST_SCHEMA_VERSION,
            "kind": "static",
            "path": str(path),
            "sha256": sha256_file(path),
            "size_bytes": len(raw_bytes),
            "ok": False,
            "findings": findings,
            "checks_passed": checks_passed,
        }
    checks_passed.append("archive_magic_ok")

    if has_index:
        checks_passed.append("archive_indexed")
    else:
        fail("missing_archive_index", "static archive is missing symbol index (/ or /SYM64/)")

    if not members:
        fail("empty_archive", "static archive contains zero object members")

    for m in members:
        mname = m["name"]
        low = Path(mname).name.lower()
        if m["is_nested_archive"] or low.endswith(".a") or low.endswith(".lib"):
            fail("nested_archive", f"archive contains nested archive blob '{mname}'")
        elif m["is_coff"]:
            fail("coff_member", f"archive member '{mname}' is a COFF object (machine=0x{m['coff_machine']:x})")
        elif m["is_bitcode"]:
            if not allow_bitcode:
                fail("bitcode_member", f"archive member '{mname}' is LLVM bitcode (LTO disabled for Android)")
        elif not m["elf"].get("is_elf"):
            fail("non_elf_member", f"archive member '{mname}' is not an ELF object")
        else:
            elf = m["elf"]
            if elf.get("class") != 2 or elf.get("data") != 1:
                fail("member_elf_class", f"archive member '{mname}' is not ELF64 little-endian")
            elif elf.get("e_type") != 1:
                fail("member_not_rel", f"archive member '{mname}' is not ET_REL (e_type={elf.get('e_type')})")
            elif elf.get("e_machine") != exp_mach_id:
                fail("member_machine_mismatch", f"archive member '{mname}' machine={elf.get('e_machine')} != expected {exp_mach_sym} ({exp_mach_id})")
        if low in FORBIDDEN_CRT_NAMES:
            fail("crt_member_forbidden", f"archive member '{mname}' is an executable CRT startup object")

    if not any(f["code"] in ("nested_archive", "coff_member", "bitcode_member", "non_elf_member", "member_elf_class", "member_not_rel", "member_machine_mismatch") for f in findings):
        checks_passed.append("archive_members_ok")
    if not any(f["code"] == "crt_member_forbidden" for f in findings):
        checks_passed.append("no_crt_members")

    ar = tools["llvm-ar"]
    r_ar = run_tool([ar, "t", str(path)])
    if r_ar.returncode != 0:
        fail("llvm_ar_failed", f"llvm-ar t failed: {r_ar.stderr.strip()}")

    nm = tools["llvm-nm"]
    r_def = run_tool([nm, "--defined-only", "--extern-only", "--format=posix", str(path)])
    if r_def.returncode != 0:
        fail("llvm_nm_failed", f"llvm-nm failed: {r_def.stderr.strip()}")
    defined_exports = parse_nm_symbols(r_def.stdout if r_def.returncode == 0 else "")

    if "main" in defined_exports:
        fail("archive_defines_main", "static archive must not define executable entry symbol 'main'")
    else:
        checks_passed.append("no_main_symbol")

    r_undef = run_tool([nm, "--undefined-only", "--format=posix", str(path)])
    undef_syms = parse_nm_symbols(r_undef.stdout if r_undef.returncode == 0 else "")
    bad_undef = sorted(s for s in undef_syms if s in FORBIDDEN_GLIBC_SYMBOLS or "@GLIBC_" in s)
    if bad_undef:
        fail("glibc_undefined_symbols", f"static archive references GLIBC-only symbol(s): {bad_undef[:10]}")
    else:
        checks_passed.append("no_glibc_undef_syms")

    if allowed_exports is not None:
        extra = sorted(s for s in defined_exports if s not in allowed_exports)
        if extra:
            fail("unapproved_exports", f"unapproved archive symbol(s): {extra}")
        else:
            checks_passed.append("approved_exports_only")
    if required_exports:
        missing = sorted(s for s in required_exports if s not in defined_exports)
        if missing:
            fail("missing_exports", f"missing required archive symbol(s): {missing}")
        else:
            checks_passed.append("required_exports_present")

    header_sha: str | None = None
    if header_path is not None:
        if not header_path.is_file():
            fail("missing_header", f"expected generated C header missing: {header_path}")
        else:
            htext = header_path.read_text(encoding="utf-8", errors="replace")
            header_sha = sha256_file(header_path)
            if not htext.strip():
                fail("empty_header", f"generated C header is empty: {header_path}")
            elif abi_symbol and abi_symbol not in htext:
                fail("header_abi_mismatch", f"header '{header_path.name}' missing ABI fingerprint symbol '{abi_symbol}'")
            elif abi_symbol and abi_symbol not in defined_exports:
                fail("archive_abi_missing", f"archive missing ABI fingerprint symbol '{abi_symbol}'")
            else:
                checks_passed.append("header_abi_match")

    return {
        "schema": MANIFEST_SCHEMA_VERSION,
        "kind": "static",
        "path": str(path),
        "filename": path.name,
        "sha256": sha256_file(path),
        "size_bytes": len(raw_bytes),
        "abi": abi,
        "machine": exp_mach_sym,
        "machine_name": exp_mach_name,
        "indexed": has_index,
        "member_count": len(members),
        "members": sorted(m["name"] for m in members),
        "exports": defined_exports,
        "header_path": str(header_path) if header_path else None,
        "header_sha256": header_sha,
        "abi_symbol": abi_symbol,
        "checks_passed": sorted(set(checks_passed)),
        "findings": findings,
        "ok": len(findings) == 0,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Audit Android NDK ELF DSOs and static archives.")
    parser.add_argument("artifact", help="Path to .so or .a artifact to audit")
    parser.add_argument("--kind", choices=("auto", "shared", "static"), default="auto")
    parser.add_argument("--abi", required=True, help="Target Android ABI (arm64-v8a or x86_64)")
    parser.add_argument("--ndk-root", help="Android NDK root (for discovering llvm-readelf/llvm-nm/llvm-ar)")
    parser.add_argument("--llvm-readelf", help="Explicit path to llvm-readelf")
    parser.add_argument("--llvm-nm", help="Explicit path to llvm-nm")
    parser.add_argument("--llvm-ar", help="Explicit path to llvm-ar")
    parser.add_argument("--expected-soname", help="Expected DT_SONAME for shared libraries")
    parser.add_argument("--expected-build-id", help="Expected GNU Build ID hex string")
    parser.add_argument("--expected-api", type=int, help="Exact expected Android API level in .note.android.ident")
    parser.add_argument("--max-api", type=int, help="Maximum allowed Android API level")
    parser.add_argument("--no-require-android-note", action="store_true", help="Disable .note.android.ident requirement")
    parser.add_argument("--allow-needed", action="append", default=[], help="Extra allowed DT_NEEDED library name")
    parser.add_argument("--allowed-exports", help="Comma-separated list or file of approved exported symbols")
    parser.add_argument("--required-exports", help="Comma-separated list or file of required exported symbols")
    parser.add_argument("--require-stripped", action="store_true", help="Fail if .symtab or .debug_* sections exist")
    parser.add_argument("--unstripped", help="Path to separate unstripped symbols DSO for Build ID match")
    parser.add_argument("--search-dir", action="append", default=[], help="Search dir for transitive DT_NEEDED closure")
    parser.add_argument("--check-closure", action="store_true", help="Audit transitive non-platform DT_NEEDED closure")
    parser.add_argument("--header", help="Generated C header path (for static archives)")
    parser.add_argument("--abi-symbol", help="Expected ABI fingerprint symbol in header and archive")
    parser.add_argument("--allow-bitcode", action="store_true", help="Allow LLVM bitcode members in static archive")
    parser.add_argument("--manifest-out", help="Write versioned JSON manifest to this path")
    args = parser.parse_args(argv)

    artifact = Path(args.artifact)
    kind = args.kind
    if kind == "auto":
        kind = "static" if artifact.suffix.lower() == ".a" else "shared"

    ndk_root = Path(args.ndk_root) if args.ndk_root else (
        Path(os.environ["AGNI_ANDROID_NDK"]) if os.environ.get("AGNI_ANDROID_NDK") else None
    )

    try:
        tools = {
            "llvm-readelf": resolve_tool(args.llvm_readelf, "llvm-readelf", ndk_root),
            "llvm-nm": resolve_tool(args.llvm_nm, "llvm-nm", ndk_root),
            "llvm-ar": resolve_tool(args.llvm_ar, "llvm-ar", ndk_root),
        }
    except FileNotFoundError as exc:
        err = {"schema": MANIFEST_SCHEMA_VERSION, "ok": False, "error": str(exc)}
        print(json.dumps(err, indent=2, sort_keys=True))
        return 2

    allowed_exports = parse_load_list_file(args.allowed_exports) if args.allowed_exports else None
    required_exports = parse_load_list_file(args.required_exports)
    allowed_needed = set(DEFAULT_ALLOWED_NDK_NEEDED) | set(args.allow_needed)
    search_dirs = [Path(d) for d in args.search_dir]

    if kind == "shared":
        report = audit_shared_library(
            path=artifact,
            abi=args.abi,
            tools=tools,
            expected_soname=args.expected_soname,
            expected_build_id=args.expected_build_id,
            expected_api=args.expected_api,
            max_api=args.max_api,
            require_android_note=not args.no_require_android_note,
            allowed_needed=allowed_needed,
            allowed_exports=allowed_exports,
            required_exports=required_exports,
            require_stripped=args.require_stripped,
            unstripped_path=Path(args.unstripped) if args.unstripped else None,
            search_dirs=search_dirs,
            visited=set(),
            check_closure=args.check_closure,
        )
    else:
        report = audit_static_archive(
            path=artifact,
            abi=args.abi,
            tools=tools,
            allowed_exports=allowed_exports,
            required_exports=required_exports,
            header_path=Path(args.header) if args.header else None,
            abi_symbol=args.abi_symbol,
            allow_bitcode=args.allow_bitcode,
        )

    rendered = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.manifest_out:
        out_path = Path(args.manifest_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(rendered, encoding="utf-8", newline="\n")
    sys.stdout.write(rendered)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
