"""Stage a self-contained private LLVM/Clang/LLD/libclang toolchain tree.

Stages pinned host binaries, multicall tool aliases (real regular-file copies,
never symlinks), matching Clang resource headers (lib/clang/<major>/include),
and compiler-rt libraries into `<stage>/lib/agni/llvm/{bin,lib}`.

Verifies:
  - No symlinks or reparse points inside source (unless --materialize-symlinks)
    or anywhere in the staged output tree.
  - Binary machine headers match the target host profile (PE32+ / ELF64).
  - PE import/delay-import/export closure on Windows and ELF64 DT_NEEDED,
    DT_RPATH/DT_RUNPATH, PT_INTERP, and SHT_DYNSYM exports on Linux.
  - Optional `patchelf` RPATH rewrite to `$ORIGIN/../lib` (bin) / `$ORIGIN` (lib).
  - `LLVMGetVersion` and every symbol listed in `src/backend/llvm/llvm_api.inc`
    (and `src/ffi/bind_c/libclang.inc` when staging libclang).

Emits:
  - `<stage>/lib/agni/llvm/provenance.json`
  - `<stage>/host-files.json` (schema 1)
  - `<stage>/toolchain.json` (schema 1)
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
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
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_HOST_TOOLCHAINS = REPO_ROOT / "cmake" / "HostToolchains.json"
DEFAULT_LLVM_API_INC = REPO_ROOT / "src" / "backend" / "llvm" / "llvm_api.inc"
DEFAULT_LIBCLANG_INC = REPO_ROOT / "src" / "ffi" / "bind_c" / "libclang.inc"

LLVM_MAJOR = 23

TARGET_SPECS: dict[str, dict[str, Any]] = {
    "linux-x64": {
        "os": "linux",
        "arch": "x86_64",
        "host_json_key": "Linux",
        "host_arch_key": "x64",
        "machine": "elf-x64",
        "interp": "/lib64/ld-linux-x86-64.so.2",
        "exe_suffix": "",
        "shared_dir": "lib",
        "compiler_rt_subdirs": ("x86_64-unknown-linux-gnu", "x86_64-pc-linux-gnu", "linux"),
        "tools": {
            "llvm": ("libLLVM-23.so", "libLLVM.so"),
            "libclang": ("libclang.so", "libclang-23.so"),
            "clang": ("clang", "clang-23"),
            "lldElf": ("ld.lld",),
            "lldCoff": ("lld-link",),
            "lldMinGW": ("ld.lld",),
            "ar": ("llvm-ar", "llvm-ar-23"),
        },
        "optional_tools": {
            "symbolizer": ("llvm-symbolizer",),
            "profdata": ("llvm-profdata",),
            "cov": ("llvm-cov",),
        },
        "multicall_names": ("ld.lld", "lld-link", "llvm-ar"),
    },
    "linux-arm64": {
        "os": "linux",
        "arch": "aarch64",
        "host_json_key": "Linux",
        "host_arch_key": "arm64",
        "machine": "elf-arm64",
        "interp": "/lib/ld-linux-aarch64.so.1",
        "exe_suffix": "",
        "shared_dir": "lib",
        "compiler_rt_subdirs": ("aarch64-unknown-linux-gnu", "aarch64-pc-linux-gnu", "linux"),
        "tools": {
            "llvm": ("libLLVM-23.so", "libLLVM.so"),
            "libclang": ("libclang.so", "libclang-23.so"),
            "clang": ("clang", "clang-23"),
            "lldElf": ("ld.lld",),
            "lldCoff": ("lld-link",),
            "lldMinGW": ("ld.lld",),
            "ar": ("llvm-ar", "llvm-ar-23"),
        },
        "optional_tools": {
            "symbolizer": ("llvm-symbolizer",),
            "profdata": ("llvm-profdata",),
            "cov": ("llvm-cov",),
        },
        "multicall_names": ("ld.lld", "lld-link", "llvm-ar"),
    },
    "windows-x64": {
        "os": "windows",
        "arch": "x86_64",
        "host_json_key": "Windows",
        "host_arch_key": "x64",
        "machine": "pe-x64",
        "interp": None,
        "exe_suffix": ".exe",
        "shared_dir": "bin",
        "compiler_rt_subdirs": ("windows", "x86_64-pc-windows-msvc"),
        "tools": {
            "llvm": ("LLVM-C.dll",),
            "libclang": ("libclang.dll",),
            "clang": ("clang.exe",),
            "lldCoff": ("lld-link.exe",),
            "lldElf": ("ld.lld.exe",),
            "ar": ("llvm-ar.exe",),
        },
        "optional_tools": {
            "symbolizer": ("llvm-symbolizer.exe",),
            "profdata": ("llvm-profdata.exe",),
            "cov": ("llvm-cov.exe",),
        },
        "multicall_names": ("ld.lld.exe", "lld-link.exe", "llvm-ar.exe"),
    },
    "windows-x64-gnu": {
        "os": "windows",
        "arch": "x86_64",
        "host_json_key": "Windows",
        "host_arch_key": "x64",
        "machine": "pe-x64",
        "interp": None,
        "exe_suffix": ".exe",
        "shared_dir": "bin",
        "compiler_rt_subdirs": ("windows", "x86_64-w64-windows-gnu"),
        "tools": {
            "llvm": ("LLVM-C.dll",),
            "libclang": ("libclang.dll",),
            "clang": ("clang.exe",),
            "lldMinGW": ("ld.lld.exe",),
            "lldCoff": ("lld-link.exe",),
            "ar": ("llvm-ar.exe",),
        },
        "optional_tools": {
            "symbolizer": ("llvm-symbolizer.exe",),
            "profdata": ("llvm-profdata.exe",),
            "cov": ("llvm-cov.exe",),
        },
        "multicall_names": ("ld.lld.exe", "lld-link.exe", "llvm-ar.exe"),
    },
}

_PE_MACHINES = {0x8664: "pe-x64", 0xAA64: "pe-arm64"}
_ELF_MACHINES = {62: "elf-x64", 183: "elf-arm64"}

OS_BASELINE_WINDOWS_DLLS = frozenset({
    "kernel32.dll", "ntdll.dll", "advapi32.dll", "user32.dll", "ws2_32.dll",
    "ole32.dll", "oleaut32.dll", "shell32.dll", "shlwapi.dll", "bcrypt.dll",
    "crypt32.dll", "version.dll", "dbghelp.dll", "psapi.dll", "rpcrt4.dll",
    "msvcrt.dll", "ucrtbase.dll", "combase.dll", "sechost.dll", "cfgmgr32.dll",
    "gdi32.dll", "imm32.dll", "winmm.dll", "winhttp.dll", "iphlpapi.dll", "netapi32.dll",
    "userenv.dll", "wintrust.dll", "ncrypt.dll", "secur32.dll", "cabinet.dll",
    "imagehlp.dll", "propsys.dll", "uxtheme.dll", "dwmapi.dll", "uuid.dll",
    "mscoree.dll", "comdlg32.dll", "comctl32.dll", "kernelbase.dll",
})
VC_RUNTIME_DLLS = frozenset({
    "vcruntime140.dll", "vcruntime140_1.dll", "vcruntime140_threads.dll",
    "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
    "concrt140.dll", "vcomp140.dll",
})
OS_BASELINE_LINUX_SOS = frozenset({
    "libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1",
    "ld-linux-x86-64.so.2", "ld-linux-aarch64.so.1", "libgcc_s.so.1",
    "libstdc++.so.6", "libutil.so.1", "libresolv.so.2", "libnsl.so.1",
    "libanl.so.1", "libz.so.1", "libmvec.so.1",
})
FORBIDDEN_HOST_RPATH_PREFIXES = (
    "/home/",
    "/root/",
    "/tmp/",
    "/var/tmp/",
    "/build/",
    "/usr/lib/llvm",
    "/usr/local/lib",
    "/opt/llvm",
)
WINDOWS_RESERVED_NAMES = frozenset({
    "CON", "PRN", "AUX", "NUL",
    *(f"COM{i}" for i in range(1, 10)),
    *(f"LPT{i}" for i in range(1, 10)),
})
WINDOWS_INVALID_CHARS = set('<>:"|?*')

_LLVM_API_RE = re.compile(r"^\s*AGNI_LLVM_(?:FN|INIT)\s*\(\s*[A-Za-z0-9_]+\s*,\s*([A-Za-z0-9_]+)\s*\)\s*(?://.*)?$")
_LIBCLANG_API_RE = re.compile(r"^\s*AGNI_CLANG_FN\s*\(\s*[^,]+,\s*[A-Za-z0-9_]+\s*,\s*([A-Za-z0-9_]+)\s*,")

# ELF64 constants
_PT_INTERP = 3
_PT_DYNAMIC = 2
_PT_LOAD = 1
_DT_NULL = 0
_DT_NEEDED = 1
_DT_STRTAB = 5
_DT_SONAME = 14
_DT_RPATH = 15
_DT_RUNPATH = 29
_SHT_DYNSYM = 11
_SHN_UNDEF = 0
_STB_GLOBAL = 1
_STB_WEAK = 2


class StageError(ValueError):
    """Raised when host LLVM staging or verification fails."""


def _is_link_or_reparse(path: Path) -> bool:
    try:
        info = path.lstat()
    except OSError as exc:
        raise StageError(f"cannot stat {path}: {exc}") from exc
    if stat.S_ISLNK(info.st_mode):
        return True
    file_attrs = getattr(info, "st_file_attributes", 0)
    reparse_flag = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400)
    return bool(file_attrs & reparse_flag)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def _validate_rel_path(rel: str) -> None:
    if not rel or rel.startswith("/") or "\\" in rel or "\x00" in rel:
        raise StageError(f"invalid relative path {rel!r}")
    if re.match(r"^[A-Za-z]:", rel):
        raise StageError(f"drive-prefixed relative path {rel!r}")
    for seg in rel.split("/"):
        if seg in ("", ".", ".."):
            raise StageError(f"traversal or empty segment in path {rel!r}")
        if any(ch in WINDOWS_INVALID_CHARS for ch in seg):
            raise StageError(f"Windows-invalid character in path {rel!r}")
        if seg.endswith(".") or seg.endswith(" "):
            raise StageError(f"trailing dot or space in path {rel!r}")
        stem = seg.split(".", 1)[0].upper()
        if stem in WINDOWS_RESERVED_NAMES:
            raise StageError(f"Windows reserved device name in path {rel!r}")


def parse_llvm_api_symbols(inc_path: Path = DEFAULT_LLVM_API_INC) -> list[str]:
    """Read required LLVM C API export names directly from llvm_api.inc."""
    if not inc_path.is_file():
        raise StageError(f"llvm_api.inc not found: {inc_path}")
    symbols: list[str] = []
    seen: set[str] = set()
    for raw_line in inc_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("//") or line.startswith("#"):
            continue
        m = _LLVM_API_RE.match(line)
        if not m:
            raise StageError(f"unrecognized entry in {inc_path}: {line!r}")
        sym = m.group(1)
        if sym not in seen:
            seen.add(sym)
            symbols.append(sym)
    if "LLVMGetVersion" not in seen:
        raise StageError(f"{inc_path} does not list LLVMGetVersion")
    return symbols


def parse_libclang_symbols(inc_path: Path = DEFAULT_LIBCLANG_INC) -> list[str]:
    """Read required libclang export names directly from libclang.inc."""
    if not inc_path.is_file():
        raise StageError(f"libclang.inc not found: {inc_path}")
    symbols: list[str] = []
    seen: set[str] = set()
    for raw_line in inc_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("//") or line.startswith("#"):
            continue
        if line.startswith("AGNI_CLANG_FN"):
            m = _LIBCLANG_API_RE.match(line)
            if not m:
                raise StageError(f"unrecognized entry in {inc_path}: {line!r}")
            sym = m.group(1)
            if sym not in seen:
                seen.add(sym)
                symbols.append(sym)
    return symbols


def _read_cstr(data: bytes, offset: int) -> str:
    if offset < 0 or offset >= len(data):
        return ""
    end = data.find(b"\x00", offset)
    if end == -1:
        end = len(data)
    return data[offset:end].decode("utf-8", errors="replace")


def _rva_to_offset(sections: list[tuple[int, int, int, int]], rva: int) -> int | None:
    for vaddr, vsize, raw_size, raw_ptr in sections:
        span = max(vsize, raw_size)
        if vaddr <= rva < vaddr + span:
            delta = rva - vaddr
            if delta < raw_size:
                return raw_ptr + delta
            return None
    return None


def inspect_pe(data: bytes, path: Path) -> dict[str, Any]:
    """Pure-Python PE32/PE32+ machine, import, delay-import, and export parser."""
    if len(data) < 64 or data[:2] != b"MZ":
        raise StageError(f"invalid PE header in {path}")
    pe_off = struct.unpack_from("<I", data, 60)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise StageError(f"invalid PE signature in {path}")
    machine, num_sections = struct.unpack_from("<HH", data, pe_off + 4)
    opt_size = struct.unpack_from("<H", data, pe_off + 20)[0]
    kind = _PE_MACHINES.get(machine)
    if kind is None:
        raise StageError(f"unsupported PE machine {machine:#x} in {path}")
    opt_off = pe_off + 24
    if opt_off + opt_size > len(data) or opt_size < 2:
        raise StageError(f"truncated PE optional header in {path}")
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x20B:  # PE32+
        dd_off = opt_off + 112
        num_dd = struct.unpack_from("<I", data, opt_off + 108)[0] if opt_size >= 112 else 0
    elif magic == 0x10B:  # PE32
        dd_off = opt_off + 96
        num_dd = struct.unpack_from("<I", data, opt_off + 92)[0] if opt_size >= 96 else 0
    else:
        raise StageError(f"unsupported PE optional header magic {magic:#x} in {path}")

    sec_off = opt_off + opt_size
    sections: list[tuple[int, int, int, int]] = []
    for i in range(num_sections):
        entry = sec_off + i * 40
        if entry + 40 > len(data):
            raise StageError(f"truncated PE section table in {path}")
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, entry + 8)
        sections.append((vaddr, vsize, raw_size, raw_ptr))

    def data_dir(index: int) -> tuple[int, int]:
        if index >= num_dd or dd_off + (index + 1) * 8 > opt_off + opt_size:
            return (0, 0)
        return struct.unpack_from("<II", data, dd_off + index * 8)

    imports: list[str] = []
    imp_rva, imp_size = data_dir(1)
    if imp_rva and imp_size:
        off = _rva_to_offset(sections, imp_rva)
        if off is not None:
            while off + 20 <= len(data):
                orig_thunk, _ts, _fwd, name_rva, first_thunk = struct.unpack_from("<IIIII", data, off)
                if orig_thunk == 0 and name_rva == 0 and first_thunk == 0:
                    break
                name_off = _rva_to_offset(sections, name_rva)
                if name_off is not None:
                    dll = _read_cstr(data, name_off)
                    if dll and dll not in imports:
                        imports.append(dll)
                off += 20

    delay_imports: list[str] = []
    dimp_rva, dimp_size = data_dir(13)
    if dimp_rva and dimp_size:
        off = _rva_to_offset(sections, dimp_rva)
        if off is not None:
            while off + 32 <= len(data):
                attrs, name_rva = struct.unpack_from("<II", data, off)
                if attrs == 0 and name_rva == 0:
                    break
                name_off = _rva_to_offset(sections, name_rva)
                if name_off is not None:
                    dll = _read_cstr(data, name_off)
                    if dll and dll not in delay_imports:
                        delay_imports.append(dll)
                off += 32

    exports: list[str] = []
    exp_rva, exp_size = data_dir(0)
    if exp_rva and exp_size:
        off = _rva_to_offset(sections, exp_rva)
        if off is not None and off + 40 <= len(data):
            num_names = struct.unpack_from("<I", data, off + 24)[0]
            names_rva = struct.unpack_from("<I", data, off + 32)[0]
            names_off = _rva_to_offset(sections, names_rva)
            if names_off is not None:
                for i in range(num_names):
                    if names_off + (i + 1) * 4 > len(data):
                        break
                    nrva = struct.unpack_from("<I", data, names_off + i * 4)[0]
                    noff = _rva_to_offset(sections, nrva)
                    if noff is not None:
                        sym = _read_cstr(data, noff)
                        if sym:
                            exports.append(sym)

    return {
        "format": "pe",
        "machine": kind,
        "imports": imports,
        "delay_imports": delay_imports,
        "exports": exports,
    }


def inspect_elf(data: bytes, path: Path) -> dict[str, Any]:
    """Pure-Python ELF64 LSB machine, INTERP, DYNAMIC, and DYNSYM export parser."""
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise StageError(f"invalid ELF header in {path}")
    if data[4] != 2 or data[5] != 1:
        raise StageError(f"non-ELF64-LSB binary: {path}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    kind = _ELF_MACHINES.get(e_machine)
    if kind is None:
        raise StageError(f"unsupported ELF machine {e_machine} in {path}")
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 54)

    loads: list[tuple[int, int, int, int]] = []
    interp: str | None = None
    dyn_off = 0
    dyn_size = 0
    for i in range(e_phnum):
        ph = e_phoff + i * e_phentsize
        if ph + 56 > len(data):
            raise StageError(f"truncated ELF program header in {path}")
        p_type, _p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz = struct.unpack_from(
            "<IIQQQQQ", data, ph
        )
        if p_type == _PT_LOAD:
            loads.append((p_vaddr, p_memsz, p_filesz, p_offset))
        elif p_type == _PT_INTERP:
            raw = data[p_offset:p_offset + p_filesz].split(b"\x00", 1)[0]
            interp = raw.decode("utf-8", errors="replace")
        elif p_type == _PT_DYNAMIC:
            dyn_off = p_offset
            dyn_size = p_filesz

    def vaddr_to_offset(va: int) -> int | None:
        for vaddr, memsz, filesz, foff in loads:
            if vaddr <= va < vaddr + max(memsz, filesz):
                delta = va - vaddr
                if delta < filesz:
                    return foff + delta
                return None
        return None

    needed: list[str] = []
    rpath: list[str] = []
    runpath: list[str] = []
    soname: str | None = None
    if dyn_off and dyn_size:
        entries: list[tuple[int, int]] = []
        strtab_va: int | None = None
        for pos in range(dyn_off, min(len(data), dyn_off + dyn_size - 15), 16):
            tag, val = struct.unpack_from("<qQ", data, pos)
            if tag == _DT_NULL:
                break
            entries.append((tag, val))
            if tag == _DT_STRTAB:
                strtab_va = val
        strtab_off = vaddr_to_offset(strtab_va) if strtab_va is not None else None
        if strtab_off is not None:
            for tag, val in entries:
                if tag == _DT_NEEDED:
                    s = _read_cstr(data, strtab_off + val)
                    if s and s not in needed:
                        needed.append(s)
                elif tag == _DT_SONAME:
                    soname = _read_cstr(data, strtab_off + val)
                elif tag == _DT_RPATH:
                    s = _read_cstr(data, strtab_off + val)
                    rpath.extend(p for p in s.split(":") if p)
                elif tag == _DT_RUNPATH:
                    s = _read_cstr(data, strtab_off + val)
                    runpath.extend(p for p in s.split(":") if p)

    exports: list[str] = []
    if e_shoff and e_shnum and e_shentsize >= 64:
        shdrs: list[tuple[int, int, int, int, int]] = []
        for i in range(e_shnum):
            sh = e_shoff + i * e_shentsize
            if sh + 64 > len(data):
                break
            _name, sh_type, _flags, _addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize = (
                struct.unpack_from("<IIQQQQIIQQ", data, sh)
            )
            shdrs.append((sh_type, sh_offset, sh_size, sh_link, sh_entsize))
        for sh_type, sh_offset, sh_size, sh_link, sh_entsize in shdrs:
            if sh_type != _SHT_DYNSYM or sh_entsize < 24 or sh_link >= len(shdrs):
                continue
            _, dstr_off, dstr_size, _, _ = shdrs[sh_link]
            for pos in range(sh_offset, min(len(data), sh_offset + sh_size - 23), sh_entsize):
                st_name, st_info, _st_other, st_shndx = struct.unpack_from("<IBBH", data, pos)
                bind = st_info >> 4
                if bind in (_STB_GLOBAL, _STB_WEAK) and st_shndx != _SHN_UNDEF and st_name < dstr_size:
                    sym = _read_cstr(data, dstr_off + st_name)
                    if sym:
                        exports.append(sym)

    return {
        "format": "elf",
        "machine": kind,
        "interp": interp,
        "soname": soname,
        "needed": needed,
        "rpath": rpath,
        "runpath": runpath,
        "exports": exports,
    }


def inspect_binary(path: Path) -> dict[str, Any]:
    """Inspect a PE32+ or ELF64 binary directly from disk."""
    data = path.read_bytes()
    if data.startswith(b"MZ"):
        return inspect_pe(data, path)
    if data.startswith(b"\x7fELF"):
        return inspect_elf(data, path)
    raise StageError(f"unrecognized executable format (expected PE or ELF64): {path}")


def verify_exports(info: dict[str, Any], required: list[str], *, label: str) -> dict[str, Any]:
    """Verify all required symbols appear in the binary's export/dynsym table."""
    available = set(info.get("exports", ()))
    missing = [sym for sym in required if sym not in available]
    if missing:
        preview = ", ".join(missing[:12])
        extra = f" (+{len(missing) - 12} more)" if len(missing) > 12 else ""
        raise StageError(f"{label} missing {len(missing)} required export(s): {preview}{extra}")
    return {
        "requiredCount": len(required),
        "exportedCount": len(available),
        "verified": True,
        "symbols": list(required),
    }


def _classify_windows_dll(dll: str, bundled_lower: set[str], allow_vc_runtime: bool) -> str:
    low = dll.lower()
    if low in bundled_lower:
        return "private-bundled"
    if low.startswith("api-ms-win-") or low.startswith("ext-ms-win-") or low in OS_BASELINE_WINDOWS_DLLS:
        return "os-baseline"
    if low in VC_RUNTIME_DLLS:
        return "vc-runtime-allowed" if allow_vc_runtime else "forbidden-vc-runtime"
    return "unresolved"


def _classify_linux_so(so_name: str, bundled: set[str]) -> str:
    if so_name in bundled:
        return "private-bundled"
    if so_name in OS_BASELINE_LINUX_SOS:
        return "os-baseline"
    return "unresolved"


def check_dependency_closure(
    binaries: list[Path],
    target: str,
    *,
    stage_root: Path,
    allow_vc_runtime: bool = False,
    allow_unresolved: bool = False,
    allow_host_rpath: bool = False,
    require_origin_rpath: bool = False,
) -> dict[str, Any]:
    """Verify machine headers and transitive dependency closure of staged binaries."""
    spec = TARGET_SPECS[target]
    expected_machine = spec["machine"]
    is_windows = spec["os"] == "windows"
    report: dict[str, Any] = {}
    infos: dict[Path, dict[str, Any]] = {}
    bundled_names: set[str] = set()

    shared_dir = stage_root / "lib" / "agni" / "llvm" / spec["shared_dir"]
    for path in binaries:
        info = inspect_binary(path)
        if info["machine"] != expected_machine:
            raise StageError(
                f"machine mismatch for {path}: expected {expected_machine}, got {info['machine']}"
            )
        infos[path] = info
        if path.parent == shared_dir:
            bundled_names.add(path.name)

    bundled_lower = {n.lower() for n in bundled_names}
    errors: list[str] = []

    for path in sorted(binaries, key=lambda p: p.as_posix()):
        info = infos[path]
        rel = path.relative_to(stage_root).as_posix()
        entry: dict[str, Any] = {"machine": info["machine"], "format": info["format"]}
        if is_windows:
            classified: dict[str, str] = {}
            for dll in info["imports"] + info["delay_imports"]:
                cls = _classify_windows_dll(dll, bundled_lower, allow_vc_runtime)
                classified[dll] = cls
                if cls == "forbidden-vc-runtime":
                    errors.append(f"{rel}: forbidden VC runtime import {dll}")
                elif cls == "unresolved" and not allow_unresolved:
                    errors.append(f"{rel}: unresolved DLL import {dll}")
            entry["imports"] = info["imports"]
            entry["delayImports"] = info["delay_imports"]
            entry["classified"] = classified
        else:
            interp = info.get("interp")
            if interp and interp != spec["interp"]:
                errors.append(f"{rel}: unexpected PT_INTERP {interp!r} (expected {spec['interp']!r})")
            classified = {}
            has_private = False
            for so in info["needed"]:
                cls = _classify_linux_so(so, bundled_names)
                classified[so] = cls
                if cls == "private-bundled":
                    has_private = True
                elif cls == "unresolved" and not allow_unresolved:
                    errors.append(f"{rel}: unresolved DT_NEEDED {so}")
            rpaths = list(info["rpath"]) + list(info["runpath"])
            for rp in rpaths:
                if not allow_host_rpath and any(rp.startswith(p) for p in FORBIDDEN_HOST_RPATH_PREFIXES):
                    errors.append(f"{rel}: forbidden build-host RPATH/RUNPATH {rp!r}")
            if require_origin_rpath and has_private:
                if not any("$ORIGIN" in rp for rp in rpaths):
                    errors.append(f"{rel}: private DT_NEEDED lacks $ORIGIN RPATH/RUNPATH")
            entry["interp"] = interp
            entry["soname"] = info.get("soname")
            entry["needed"] = info["needed"]
            entry["rpath"] = info["rpath"]
            entry["runpath"] = info["runpath"]
            entry["classified"] = classified
        report[rel] = entry

    if errors:
        raise StageError("dependency closure failed:\n  - " + "\n  - ".join(errors))
    return report


def _resolve_pin(host_toolchains_path: Path, target: str, pin_key: str) -> tuple[str, str | None]:
    spec = TARGET_SPECS[target]
    data = json.loads(host_toolchains_path.read_text(encoding="utf-8"))
    host_name = spec["host_json_key"]
    arch_name = spec["host_arch_key"]
    if pin_key == "release":
        version = data.get("hosts", {}).get(host_name, {}).get(arch_name, {}).get("release") or data["release"]
    elif pin_key == "local":
        version = data.get("hosts", {}).get(host_name, {}).get(arch_name, {}).get("local") or data["local"][host_name]
    else:
        version = pin_key
    ver_entry = data.get("versions", {}).get(version, {})
    sha = ver_entry.get("archives", {}).get(host_name, {}).get(arch_name, {}).get("sha256")
    return version, sha


def _copy_regular(src: Path, dst: Path, *, executable: bool, materialize_symlinks: bool) -> None:
    if not materialize_symlinks and _is_link_or_reparse(src):
        raise StageError(f"refusing symlink source {src}")
    resolved = src.resolve(strict=True)
    if not resolved.is_file():
        raise StageError(f"source is not a regular file: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    if os.path.lexists(dst):
        raise StageError(f"refusing to overwrite existing destination {dst}")
    shutil.copy2(resolved, dst)
    if _is_link_or_reparse(dst):
        dst.unlink(missing_ok=True)
        raise StageError(f"staged entry unexpectedly became a link: {dst}")
    if executable and os.name != "nt":
        dst.chmod(0o755)


def _copy_tree_regular(
    src: Path, dst: Path, *, materialize_symlinks: bool, exclude_prefixes: tuple[str, ...] = ()
) -> int:
    if not materialize_symlinks and _is_link_or_reparse(src):
        raise StageError(f"refusing symlink directory {src}")
    total_bytes = 0
    for root, dirs, files in os.walk(src, followlinks=False):
        root_p = Path(root)
        dirs.sort()
        files.sort()
        for d in dirs:
            dp = root_p / d
            if not materialize_symlinks and _is_link_or_reparse(dp):
                raise StageError(f"refusing symlink directory {dp}")
        rel_dir = root_p.relative_to(src)
        (dst / rel_dir).mkdir(parents=True, exist_ok=True)
        for fname in files:
            if exclude_prefixes and any(fname.startswith(pfx) for pfx in exclude_prefixes):
                continue
            fp = root_p / fname
            out_fp = dst / rel_dir / fname
            exec_bit = False
            if os.name != "nt":
                try:
                    exec_bit = bool(fp.lstat().st_mode & 0o111)
                except OSError:
                    exec_bit = False
            _copy_regular(fp, out_fp, executable=exec_bit, materialize_symlinks=materialize_symlinks)
            total_bytes += out_fp.stat().st_size
    return total_bytes


def _verify_no_links_in_tree(root: Path) -> None:
    if _is_link_or_reparse(root):
        raise StageError(f"staged root is a symlink/reparse point: {root}")
    for current, dirs, files in os.walk(root, followlinks=False):
        cur_p = Path(current)
        for name in sorted(dirs + files):
            entry = cur_p / name
            if _is_link_or_reparse(entry):
                raise StageError(f"forbidden symlink/reparse point in staged tree: {entry}")


def _strip_elf_linux(binaries: list[Path]) -> bool:
    strip_exe = shutil.which("llvm-strip") or shutil.which("strip")
    if not strip_exe:
        return False
    for path in binaries:
        res = subprocess.run([strip_exe, "--strip-unneeded", str(path)], capture_output=True, text=True)
        if res.returncode != 0:
            raise StageError(f"strip failed on {path}: {res.stderr.strip()}")
    return True


def _patch_rpath_linux(binaries: list[Path], stage_llvm: Path) -> bool:
    patchelf = shutil.which("patchelf")
    if not patchelf:
        return False
    bin_dir = stage_llvm / "bin"
    for path in binaries:
        rpath = "$ORIGIN/../lib" if path.parent == bin_dir else "$ORIGIN"
        res = subprocess.run([patchelf, "--set-rpath", rpath, str(path)], capture_output=True, text=True)
        if res.returncode != 0:
            raise StageError(f"patchelf failed on {path}: {res.stderr.strip()}")
    return True


def _find_tool(llvm_root: Path, subdirs: tuple[str, ...], candidates: tuple[str, ...]) -> Path | None:
    for sub in subdirs:
        base = llvm_root / sub
        for name in candidates:
            cand = base / name
            if os.path.lexists(cand):
                return cand
    return None


@dataclass
class StageOptions:
    llvm_root: Path
    stage_dir: Path
    target: str
    pin_key: str = "release"
    host_toolchains: Path = DEFAULT_HOST_TOOLCHAINS
    llvm_api_inc: Path = DEFAULT_LLVM_API_INC
    libclang_inc: Path = DEFAULT_LIBCLANG_INC
    build_id: str = "dev"
    llvm_version_override: str | None = None
    source_sha256: str | None = None
    materialize_symlinks: bool = False
    strip_binaries: bool = False
    patch_rpath: bool = False
    skip_export_check: bool = False
    allow_vc_runtime: bool = False
    allow_unresolved: bool = False
    allow_host_rpath: bool = False
    require_origin_rpath: bool = False
    extra_shared_libs: tuple[Path, ...] = ()
    targets_entries: tuple[dict[str, str], ...] = ()
    include_optional_tools: bool = True


def stage_host_llvm(opts: StageOptions) -> dict[str, Any]:
    """Execute full host LLVM staging, verification, provenance & manifest generation."""
    if opts.target not in TARGET_SPECS:
        raise StageError(f"unsupported target profile {opts.target!r}")
    spec = TARGET_SPECS[opts.target]
    is_windows = spec["os"] == "windows"

    if opts.llvm_version_override:
        llvm_version = opts.llvm_version_override
        source_sha = opts.source_sha256
    else:
        llvm_version, pinned_sha = _resolve_pin(opts.host_toolchains, opts.target, opts.pin_key)
        source_sha = opts.source_sha256 or pinned_sha

    major_str = llvm_version.split(".", 1)[0]
    if major_str != str(LLVM_MAJOR):
        raise StageError(f"LLVM pin {llvm_version!r} is not major {LLVM_MAJOR}")

    llvm_root = opts.llvm_root
    if not llvm_root.is_dir():
        raise StageError(f"LLVM source root does not exist: {llvm_root}")

    stage_root = opts.stage_dir
    stage_llvm = stage_root / "lib" / "agni" / "llvm"
    stage_bin = stage_llvm / "bin"
    stage_lib = stage_llvm / "lib"
    stage_bin.mkdir(parents=True, exist_ok=True)
    stage_lib.mkdir(parents=True, exist_ok=True)

    staged_tools_rel: dict[str, str] = {}
    staged_binaries: list[Path] = []
    staged_dsts: set[Path] = set()
    component_bytes: dict[str, int] = {
        "bin": 0,
        "lib": 0,
        "resourceHeaders": 0,
        "compilerRt": 0,
    }
    role_by_rel: dict[str, tuple[str, str, bool]] = {}  # rel -> (role, component, executable)

    # 1. Stage required tools (preserving multicall basenames as real copies).
    for role, candidates in spec["tools"].items():
        if role in ("llvm", "libclang"):
            search_dirs = (spec["shared_dir"], "lib", "bin")
            dst_dir = stage_bin if spec["shared_dir"] == "bin" else stage_lib
            comp = "bin" if dst_dir == stage_bin else "lib"
        else:
            search_dirs = ("bin",)
            dst_dir = stage_bin
            comp = "bin"
        src = _find_tool(llvm_root, search_dirs, candidates)
        if src is None:
            raise StageError(f"missing required LLVM tool for role {role!r} (tried {candidates}) in {llvm_root}")
        # Preserve multicall basename from the source entry (never collapsed to lld).
        dst = dst_dir / src.name
        if dst in staged_dsts:
            # Alias already staged by another role in this run (e.g. lldElf & lldMinGW -> ld.lld).
            rel = dst.relative_to(stage_root).as_posix()
            staged_tools_rel[role] = rel
            continue
        _copy_regular(src, dst, executable=True, materialize_symlinks=opts.materialize_symlinks)
        staged_dsts.add(dst)
        size = dst.stat().st_size
        component_bytes[comp] += size
        rel = dst.relative_to(stage_root).as_posix()
        staged_tools_rel[role] = rel
        staged_binaries.append(dst)
        role_by_rel[rel] = (role, comp, True)

    # 2. Stage optional companion tools when present.
    if opts.include_optional_tools:
        for role, candidates in spec["optional_tools"].items():
            src = _find_tool(llvm_root, ("bin",), candidates)
            if src is None:
                continue
            dst = stage_bin / src.name
            if dst in staged_dsts:
                staged_tools_rel[role] = dst.relative_to(stage_root).as_posix()
                continue
            _copy_regular(src, dst, executable=True, materialize_symlinks=opts.materialize_symlinks)
            staged_dsts.add(dst)
            component_bytes["bin"] += dst.stat().st_size
            rel = dst.relative_to(stage_root).as_posix()
            staged_tools_rel[role] = rel
            staged_binaries.append(dst)
            role_by_rel[rel] = (role, "bin", True)

    # 3. Stage explicit extra shared libs (transitive private deps).
    shared_dst_dir = stage_bin if spec["shared_dir"] == "bin" else stage_lib
    shared_comp = "bin" if shared_dst_dir == stage_bin else "lib"
    for extra in opts.extra_shared_libs:
        dst = shared_dst_dir / extra.name
        _copy_regular(extra, dst, executable=True, materialize_symlinks=opts.materialize_symlinks)
        component_bytes[shared_comp] += dst.stat().st_size
        rel = dst.relative_to(stage_root).as_posix()
        staged_binaries.append(dst)
        role_by_rel[rel] = ("shared-dep", shared_comp, True)

    # 4. Stage Clang resource headers: lib/clang/<major>/include.
    res_src = llvm_root / "lib" / "clang" / major_str / "include"
    if not res_src.is_dir():
        raise StageError(f"missing Clang resource headers directory: {res_src}")
    for req_hdr in ("stddef.h", "stdint.h"):
        if not (res_src / req_hdr).exists():
            raise StageError(f"missing required Clang builtin header: {res_src / req_hdr}")
    res_dst = stage_lib / "clang" / major_str / "include"
    component_bytes["resourceHeaders"] += _copy_tree_regular(
        res_src, res_dst, materialize_symlinks=opts.materialize_symlinks
    )
    for fp in sorted(res_dst.rglob("*")):
        if fp.is_file():
            role_by_rel[fp.relative_to(stage_root).as_posix()] = ("resource-header", "resourceHeaders", False)

    # 5. Stage compiler-rt libs when present.
    rt_base_src = llvm_root / "lib" / "clang" / major_str / "lib"
    if rt_base_src.is_dir():
        for subdir in spec["compiler_rt_subdirs"]:
            sub_src = rt_base_src / subdir
            if sub_src.is_dir():
                sub_dst = stage_lib / "clang" / major_str / "lib" / subdir
                component_bytes["compilerRt"] += _copy_tree_regular(
                    sub_src,
                    sub_dst,
                    materialize_symlinks=opts.materialize_symlinks,
                    exclude_prefixes=("libflang_rt",),
                )
                for fp in sorted(sub_dst.rglob("*")):
                    if fp.is_file():
                        role_by_rel[fp.relative_to(stage_root).as_posix()] = ("compiler-rt", "compilerRt", False)

    # 6. Strictly confirm zero symlinks / reparse points anywhere in staged tree.
    _verify_no_links_in_tree(stage_llvm)

    # 7. Optional strip unneeded symbols on Linux ELF binaries and patch $ORIGIN RPATH.
    if opts.strip_binaries and not is_windows and _strip_elf_linux(staged_binaries):
        # Recalculate bin/lib byte totals after stripping.
        component_bytes["bin"] = sum(
            (stage_root / rel).stat().st_size for rel, (_, c, _) in role_by_rel.items() if c == "bin"
        )
        component_bytes["lib"] = sum(
            (stage_root / rel).stat().st_size for rel, (_, c, _) in role_by_rel.items() if c == "lib"
        )
    rpath_patched = False
    if opts.patch_rpath and not is_windows:
        rpath_patched = _patch_rpath_linux(staged_binaries, stage_llvm)

    # 8. Verify LLVMGetVersion + llvm_api.inc (and libclang.inc) exports.
    llvm_symbols = parse_llvm_api_symbols(opts.llvm_api_inc)
    libclang_symbols = parse_libclang_symbols(opts.libclang_inc) if opts.libclang_inc.is_file() else []
    exported_report: dict[str, Any] = {}
    if not opts.skip_export_check:
        llvm_bin = stage_root / staged_tools_rel["llvm"]
        llvm_info = inspect_binary(llvm_bin)
        exported_report["llvm"] = verify_exports(llvm_info, llvm_symbols, label=llvm_bin.name)
        if "libclang" in staged_tools_rel and libclang_symbols:
            lc_bin = stage_root / staged_tools_rel["libclang"]
            lc_info = inspect_binary(lc_bin)
            exported_report["libclang"] = verify_exports(lc_info, libclang_symbols, label=lc_bin.name)
    else:
        exported_report["llvm"] = {
            "requiredCount": len(llvm_symbols),
            "verified": False,
            "symbols": llvm_symbols,
        }
        if libclang_symbols:
            exported_report["libclang"] = {
                "requiredCount": len(libclang_symbols),
                "verified": False,
                "symbols": libclang_symbols,
            }

    # 9. Inspect PE/ELF dependency closure.
    closure_report = check_dependency_closure(
        staged_binaries,
        opts.target,
        stage_root=stage_root,
        allow_vc_runtime=opts.allow_vc_runtime,
        allow_unresolved=opts.allow_unresolved,
        allow_host_rpath=opts.allow_host_rpath,
        require_origin_rpath=opts.require_origin_rpath,
    )

    # 10. Emit provenance.json.
    total_bytes = sum(component_bytes.values())
    provenance_path = stage_llvm / "provenance.json"
    provenance: dict[str, Any] = {
        "schema": 1,
        "target": opts.target,
        "llvmPin": {
            "key": opts.pin_key,
            "version": llvm_version,
            "major": LLVM_MAJOR,
            "sourceSha256": source_sha,
        },
        "rpathPatched": rpath_patched,
        "tools": staged_tools_rel,
        "exportedSymbols": exported_report,
        "dependencies": closure_report,
        "components": {
            **component_bytes,
            "totalBytes": total_bytes,
        },
    }
    provenance_text = json.dumps(provenance, indent=2, sort_keys=True) + "\n"
    provenance_path.write_text(provenance_text, encoding="utf-8")
    prov_rel = provenance_path.relative_to(stage_root).as_posix()
    role_by_rel[prov_rel] = ("provenance", "metadata", False)

    # 11. Emit host-files.json (schema 1) over all staged regular files.
    files_list: list[dict[str, Any]] = []
    seen_lower: set[str] = set()
    for fp in sorted(stage_root.rglob("*"), key=lambda p: p.relative_to(stage_root).as_posix()):
        if not fp.is_file():
            continue
        rel = fp.relative_to(stage_root).as_posix()
        if rel in ("host-files.json", "toolchain.json"):
            continue
        _validate_rel_path(rel)
        low = rel.lower()
        if low in seen_lower:
            raise StageError(f"case-folding path collision detected: {rel}")
        seen_lower.add(low)
        role, comp, is_exec = role_by_rel.get(rel, ("asset", "other", False))
        entry: dict[str, Any] = {
            "path": rel,
            "size": fp.stat().st_size,
            "sha256": _sha256_file(fp),
            "role": role,
            "executable": is_exec,
            "component": comp,
        }
        if fp in staged_binaries:
            entry["machine"] = spec["machine"]
        files_list.append(entry)

    host_files_path = stage_root / "host-files.json"
    host_files_obj = {"schema": 1, "files": files_list}
    host_files_text = json.dumps(host_files_obj, indent=2, sort_keys=True) + "\n"
    host_files_path.write_text(host_files_text, encoding="utf-8")
    host_files_sha = _sha256_file(host_files_path)

    # 12. Emit toolchain.json (schema 1).
    toolchain_path = stage_root / "toolchain.json"
    toolchain_obj = {
        "schema": 1,
        "id": f"{llvm_version}-portable-{opts.target}-{opts.build_id}",
        "compilerBuildId": opts.build_id,
        "host": {"os": spec["os"], "arch": spec["arch"]},
        "mode": "bundled",
        "defaultProfile": opts.target,
        "llvm": {
            "version": llvm_version,
            "resourceDir": f"lib/agni/llvm/lib/clang/{major_str}",
        },
        "tools": staged_tools_rel,
        "inventory": {"path": "host-files.json", "sha256": host_files_sha},
        "sdkSchemas": [1, 2],
        "runtimeAbis": [1],
        "features": ["native", "c-import", "c-source"],
        "mandatoryFeatures": ["native"],
        "targets": list(opts.targets_entries),
    }
    toolchain_path.write_text(json.dumps(toolchain_obj, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return {
        "provenance": provenance,
        "hostFiles": host_files_obj,
        "toolchain": toolchain_obj,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--llvm-root", type=Path, required=True, help="pinned LLVM installation root")
    parser.add_argument("--stage", type=Path, required=True, help="output staging root")
    parser.add_argument("--target", choices=sorted(TARGET_SPECS), required=True, help="host target profile")
    parser.add_argument("--pin-key", default="release", help="HostToolchains.json pin key (release, local, or version)")
    parser.add_argument("--host-toolchains", type=Path, default=DEFAULT_HOST_TOOLCHAINS)
    parser.add_argument("--llvm-api-inc", type=Path, default=DEFAULT_LLVM_API_INC)
    parser.add_argument("--libclang-inc", type=Path, default=DEFAULT_LIBCLANG_INC)
    parser.add_argument("--build-id", default="dev", help="compiler build identifier")
    parser.add_argument("--llvm-version", default=None, help="explicit LLVM version override")
    parser.add_argument("--source-sha256", default=None, help="source archive SHA-256 provenance")
    parser.add_argument("--materialize-symlinks", action="store_true",
                        help="dereference source symlinks into regular file copies")
    parser.add_argument("--strip-binaries", action="store_true",
                        help="strip unneeded symbols on Linux ELF binaries")
    parser.add_argument("--patch-rpath", action="store_true",
                        help="use patchelf on Linux to set $ORIGIN/../lib / $ORIGIN")
    parser.add_argument("--skip-export-check", action="store_true")
    parser.add_argument("--allow-vc-runtime", action="store_true")
    parser.add_argument("--allow-unresolved", action="store_true")
    parser.add_argument("--allow-host-rpath", action="store_true")
    parser.add_argument("--require-origin-rpath", action="store_true")
    parser.add_argument("--extra-shared-lib", type=Path, action="append", default=[])
    parser.add_argument("--no-optional-tools", action="store_true")
    args = parser.parse_args(argv)

    try:
        stage_host_llvm(
            StageOptions(
                llvm_root=args.llvm_root,
                stage_dir=args.stage,
                target=args.target,
                pin_key=args.pin_key,
                host_toolchains=args.host_toolchains,
                llvm_api_inc=args.llvm_api_inc,
                libclang_inc=args.libclang_inc,
                build_id=args.build_id,
                llvm_version_override=args.llvm_version,
                source_sha256=args.source_sha256,
                materialize_symlinks=args.materialize_symlinks,
                strip_binaries=args.strip_binaries,
                patch_rpath=args.patch_rpath,
                skip_export_check=args.skip_export_check,
                allow_vc_runtime=args.allow_vc_runtime,
                allow_unresolved=args.allow_unresolved,
                allow_host_rpath=args.allow_host_rpath,
                require_origin_rpath=args.require_origin_rpath,
                extra_shared_libs=tuple(args.extra_shared_lib),
                include_optional_tools=not args.no_optional_tools,
            )
        )
    except StageError as exc:
        print(f"error: stage_host_llvm: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
