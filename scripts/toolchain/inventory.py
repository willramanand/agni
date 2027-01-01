"""Phase 01 dependency inventory generator and PE32+/ELF64 binary inspectors.

Generates:
  - <out>/inputs.json
  - <out>/dependencies.csv
  - <out>/compatibility.md

Usage:
  python -IB scripts/toolchain/inventory.py --out baseline [--target <profile>]
      [--binary <path> ...] [--root <dir>] [--archive <path> ...] [--mode clean|provisioned]
"""

from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys
from typing import Any

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from toolchain import (  # noqa: E402
    HOST_TOOLCHAINS_PATH,
    POLICY_PATH,
    REPO_ROOT,
    load_host_toolchains,
    load_portable_policy,
    resolve_profile_llvm_pin,
    sha256_file,
)

CSV_COLUMNS = (
    "operation",
    "host",
    "target",
    "component",
    "source",
    "expected_resolution",
    "actual_resolution",
    "owner",
    "redistribution_status",
    "bytes",
    "evidence",
    "proposed_action",
)

PE_MACHINES = {
    0x014C: "IMAGE_FILE_MACHINE_I386",
    0x8664: "IMAGE_FILE_MACHINE_AMD64",
    0xAA64: "IMAGE_FILE_MACHINE_ARM64",
}

ELF_MACHINES = {
    3: "EM_386",
    62: "EM_X86_64",
    183: "EM_AARCH64",
}

PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3

DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5
DT_STRSZ = 10
DT_SONAME = 14
DT_RPATH = 15
DT_RUNPATH = 29
DT_VERNEED = 0x6FFFFFFE
DT_VERNEEDNUM = 0x6FFFFFFF

MAX_PE_IMPORTS = 4096
MAX_ELF_DYN = 4096
MAX_CSTRING_LEN = 4096
WINDOWS_DRIVE_RE = re.compile(r"^[A-Za-z]:[\\/]")


def detect_host_profile() -> str:
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64", "x64"):
        arch = "x64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        arch = machine
    if sys.platform.startswith("win"):
        return f"windows-{arch}"
    if sys.platform.startswith("linux"):
        return f"linux-{arch}"
    return f"{sys.platform}-{arch}"


def _read_c_string(buf: bytes, offset: int, limit: int | None = None) -> str:
    if offset < 0 or offset >= len(buf):
        raise ValueError(f"string offset out of bounds: {offset}")
    end = len(buf) if limit is None else min(len(buf), offset + limit)
    nul = buf.find(b"\x00", offset, end)
    if nul == -1:
        raise ValueError(f"unterminated C string at offset {offset}")
    return buf[offset:nul].decode("ascii", errors="replace")


def parse_pe_imports(source: bytes | Path) -> dict[str, Any]:
    """Parse PE32/PE32+ import and delay-load directories directly from binary bytes."""
    buf = source.read_bytes() if isinstance(source, Path) else bytes(source)
    if len(buf) < 64 or buf[:2] != b"MZ":
        raise ValueError("not a PE binary (missing MZ signature)")
    pe_off = struct.unpack_from("<I", buf, 0x3C)[0]
    if pe_off + 24 > len(buf) or buf[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("invalid PE signature")

    machine_id, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", buf, pe_off + 4)
    opt_off = pe_off + 24
    if opt_off + opt_size > len(buf) or opt_size < 2:
        raise ValueError("truncated PE optional header")

    magic = struct.unpack_from("<H", buf, opt_off)[0]
    if magic == 0x20B:
        pe_type = "PE32+"
        if opt_size < 112:
            raise ValueError("truncated PE32+ optional header")
        image_base = struct.unpack_from("<Q", buf, opt_off + 24)[0]
        size_of_headers = struct.unpack_from("<I", buf, opt_off + 60)[0]
        num_rva_and_sizes = struct.unpack_from("<I", buf, opt_off + 108)[0]
        dd_off = opt_off + 112
    elif magic == 0x10B:
        pe_type = "PE32"
        if opt_size < 96:
            raise ValueError("truncated PE32 optional header")
        image_base = struct.unpack_from("<I", buf, opt_off + 28)[0]
        size_of_headers = struct.unpack_from("<I", buf, opt_off + 60)[0]
        num_rva_and_sizes = struct.unpack_from("<I", buf, opt_off + 92)[0]
        dd_off = opt_off + 96
    else:
        raise ValueError(f"unsupported PE optional header magic: {magic:#x}")

    sec_off = opt_off + opt_size
    if sec_off + num_sections * 40 > len(buf):
        raise ValueError("truncated PE section table")

    sections: list[tuple[int, int, int, int]] = []
    for i in range(num_sections):
        off = sec_off + i * 40
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", buf, off + 8)
        sections.append((vaddr, vsize, raw_ptr, raw_size))

    def rva_to_offset(rva: int) -> int:
        if rva < size_of_headers and rva < len(buf):
            return rva
        for vaddr, vsize, raw_ptr, raw_size in sections:
            span = max(vsize, raw_size)
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta < raw_size and raw_ptr + delta < len(buf):
                    return raw_ptr + delta
                raise ValueError(f"RVA {rva:#x} maps into uninitialized section data")
        raise ValueError(f"RVA {rva:#x} does not fall in any PE section")

    def data_directory(index: int) -> tuple[int, int]:
        if index >= num_rva_and_sizes:
            return 0, 0
        entry_off = dd_off + index * 8
        if entry_off + 8 > opt_off + opt_size:
            return 0, 0
        return struct.unpack_from("<II", buf, entry_off)

    errors: list[str] = []
    imports: list[str] = []
    delay_imports: list[str] = []

    imp_rva, imp_size = data_directory(1)
    if imp_rva:
        try:
            imp_off = rva_to_offset(imp_rva)
            max_entries = MAX_PE_IMPORTS
            if imp_size:
                max_entries = min(max_entries, max(1, imp_size // 20))
            for idx in range(max_entries):
                pos = imp_off + idx * 20
                if pos + 20 > len(buf):
                    errors.append(f"import descriptor {idx} truncated")
                    break
                fields = struct.unpack_from("<IIIII", buf, pos)
                if fields == (0, 0, 0, 0, 0):
                    break
                name_rva = fields[3]
                if not name_rva:
                    continue
                dll = _read_c_string(buf, rva_to_offset(name_rva), MAX_CSTRING_LEN)
                imports.append(dll)
        except ValueError as exc:
            errors.append(f"import directory: {exc}")

    delay_rva, delay_size = data_directory(13)
    if delay_rva:
        try:
            d_off = rva_to_offset(delay_rva)
            max_entries = MAX_PE_IMPORTS
            if delay_size:
                max_entries = min(max_entries, max(1, delay_size // 32))
            for idx in range(max_entries):
                pos = d_off + idx * 32
                if pos + 32 > len(buf):
                    errors.append(f"delay-load descriptor {idx} truncated")
                    break
                fields = struct.unpack_from("<IIIIIIII", buf, pos)
                if fields == (0, 0, 0, 0, 0, 0, 0, 0):
                    break
                attrs, dll_name_val = fields[0], fields[1]
                if not dll_name_val:
                    continue
                name_rva = dll_name_val if (attrs & 1) else (dll_name_val - image_base)
                dll = _read_c_string(buf, rva_to_offset(name_rva), MAX_CSTRING_LEN)
                delay_imports.append(dll)
        except ValueError as exc:
            errors.append(f"delay-load directory: {exc}")

    all_imports = list(dict.fromkeys([*imports, *delay_imports]))
    return {
        "format": "pe",
        "peType": pe_type,
        "machine": PE_MACHINES.get(machine_id, f"0x{machine_id:04x}"),
        "machineId": machine_id,
        "imageBase": image_base,
        "imports": imports,
        "delayImports": delay_imports,
        "allImports": all_imports,
        "errors": errors,
    }


def parse_pe_imports_with_fallback(path: Path, llvm_readobj: str | None = None) -> dict[str, Any]:
    """Parse PE imports with pure Python, optionally falling back to llvm-readobj."""
    result = parse_pe_imports(path)
    if llvm_readobj and result["errors"] and not result["allImports"]:
        proc = subprocess.run(
            [llvm_readobj, "--coff-imports", str(path)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
        )
        if proc.returncode == 0:
            found: list[str] = []
            for line in proc.stdout.splitlines():
                stripped = line.strip()
                if stripped.startswith("Name:"):
                    dll = stripped.split(":", 1)[1].strip()
                    if dll:
                        found.append(dll)
            if found:
                result["imports"] = list(dict.fromkeys(found))
                result["allImports"] = list(dict.fromkeys([*result["imports"], *result["delayImports"]]))
                result["parser"] = "llvm-readobj-fallback"
                return result
    result["parser"] = "pure-python"
    return result


def parse_elf_dynamic(source: bytes | Path) -> dict[str, Any]:
    """Parse ELF64 PT_INTERP, PT_DYNAMIC (DT_NEEDED, DT_RPATH, DT_RUNPATH, DT_SONAME, DT_VERNEED)."""
    buf = source.read_bytes() if isinstance(source, Path) else bytes(source)
    if len(buf) < 64 or buf[:4] != b"\x7fELF":
        raise ValueError("not an ELF binary (missing magic)")
    ei_class = buf[4]
    ei_data = buf[5]
    if ei_class != 2:
        raise ValueError(f"unsupported ELF class {ei_class} (expected ELF64)")
    if ei_data == 1:
        endian = "<"
        endian_name = "LSB"
    elif ei_data == 2:
        endian = ">"
        endian_name = "MSB"
    else:
        raise ValueError(f"unsupported ELF data encoding {ei_data}")

    _, e_machine, _, _, e_phoff, e_shoff, _, _, e_phentsize, e_phnum, e_shentsize, e_shnum, _ = (
        struct.unpack_from(f"{endian}HHIQQQIHHHHHH", buf, 16)
    )

    loads: list[tuple[int, int, int]] = []
    interp_seg: tuple[int, int] | None = None
    dyn_seg: tuple[int, int] | None = None
    if e_phoff and e_phnum:
        if e_phentsize < 56:
            raise ValueError(f"invalid ELF64 program header entry size: {e_phentsize}")
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            if off + 56 > len(buf):
                raise ValueError(f"truncated ELF64 program header {i}")
            p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
                f"{endian}IIQQQQQQ", buf, off
            )
            if p_type == PT_LOAD and p_filesz > 0:
                loads.append((p_vaddr, p_offset, p_filesz))
            elif p_type == PT_INTERP and p_filesz > 0:
                interp_seg = (p_offset, p_filesz)
            elif p_type == PT_DYNAMIC and p_filesz > 0:
                dyn_seg = (p_offset, p_filesz)

    def vaddr_to_offset(vaddr: int) -> int | None:
        for seg_vaddr, seg_off, seg_filesz in loads:
            if seg_vaddr <= vaddr < seg_vaddr + seg_filesz:
                pos = seg_off + (vaddr - seg_vaddr)
                if pos < len(buf):
                    return pos
        return None

    errors: list[str] = []
    interpreter: str | None = None
    if interp_seg is not None:
        p_off, p_size = interp_seg
        try:
            interpreter = _read_c_string(buf, p_off, min(p_size, MAX_CSTRING_LEN))
        except ValueError as exc:
            errors.append(f"PT_INTERP: {exc}")

    needed_offsets: list[int] = []
    rpath_offsets: list[int] = []
    runpath_offsets: list[int] = []
    soname_offset: int | None = None
    strtab_vaddr: int | None = None
    strtab_size: int | None = None
    verneed_vaddr: int | None = None
    verneed_num = 0

    if dyn_seg is not None:
        d_off, d_size = dyn_seg
        max_entries = min(MAX_ELF_DYN, d_size // 16)
        for idx in range(max_entries):
            pos = d_off + idx * 16
            if pos + 16 > len(buf):
                errors.append(f"PT_DYNAMIC entry {idx} truncated")
                break
            d_tag, d_val = struct.unpack_from(f"{endian}qQ", buf, pos)
            if d_tag == DT_NULL:
                break
            if d_tag == DT_NEEDED:
                needed_offsets.append(d_val)
            elif d_tag == DT_STRTAB:
                strtab_vaddr = d_val
            elif d_tag == DT_STRSZ:
                strtab_size = d_val
            elif d_tag == DT_SONAME:
                soname_offset = d_val
            elif d_tag == DT_RPATH:
                rpath_offsets.append(d_val)
            elif d_tag == DT_RUNPATH:
                runpath_offsets.append(d_val)
            elif d_tag == DT_VERNEED:
                verneed_vaddr = d_val
            elif d_tag == DT_VERNEEDNUM:
                verneed_num = d_val

    strtab_off: int | None = None
    if strtab_vaddr is not None:
        strtab_off = vaddr_to_offset(strtab_vaddr)
    if strtab_off is None and e_shoff and e_shnum and e_shentsize >= 64:
        for i in range(e_shnum):
            soff = e_shoff + i * e_shentsize
            if soff + 64 > len(buf):
                break
            _, sh_type, _, sh_addr, sh_offset, sh_size = struct.unpack_from(
                f"{endian}IIQQQQ", buf, soff
            )
            # SHT_STRTAB = 3; match virtual address if known
            if sh_type == 3 and strtab_vaddr is not None and sh_addr == strtab_vaddr:
                strtab_off = sh_offset
                strtab_size = strtab_size or sh_size
                break

    def read_dynstr(name_off: int) -> str:
        if strtab_off is None:
            raise ValueError("DT_STRTAB could not be mapped to file offset")
        if strtab_size is not None and name_off >= strtab_size:
            raise ValueError(f"string offset {name_off} exceeds DT_STRSZ {strtab_size}")
        limit = (strtab_size - name_off) if strtab_size is not None else MAX_CSTRING_LEN
        return _read_c_string(buf, strtab_off + name_off, min(limit, MAX_CSTRING_LEN))

    needed: list[str] = []
    rpaths: list[str] = []
    runpaths: list[str] = []
    soname: str | None = None
    verneed: list[dict[str, Any]] = []

    if dyn_seg is not None and (needed_offsets or rpath_offsets or runpath_offsets or soname_offset is not None):
        if strtab_off is None:
            errors.append("DT_STRTAB missing or unmapped")
        else:
            for noff in needed_offsets:
                try:
                    needed.append(read_dynstr(noff))
                except ValueError as exc:
                    errors.append(f"DT_NEEDED({noff}): {exc}")
            for roff in rpath_offsets:
                try:
                    val = read_dynstr(roff)
                    rpaths.extend(p for p in val.split(":") if p)
                except ValueError as exc:
                    errors.append(f"DT_RPATH({roff}): {exc}")
            for roff in runpath_offsets:
                try:
                    val = read_dynstr(roff)
                    runpaths.extend(p for p in val.split(":") if p)
                except ValueError as exc:
                    errors.append(f"DT_RUNPATH({roff}): {exc}")
            if soname_offset is not None:
                try:
                    soname = read_dynstr(soname_offset)
                except ValueError as exc:
                    errors.append(f"DT_SONAME({soname_offset}): {exc}")

    if verneed_vaddr is not None and verneed_num > 0 and strtab_off is not None:
        vn_off = vaddr_to_offset(verneed_vaddr)
        if vn_off is None:
            errors.append("DT_VERNEED could not be mapped to file offset")
        else:
            cur = vn_off
            for _ in range(min(verneed_num, 256)):
                if cur + 16 > len(buf):
                    errors.append("DT_VERNEED entry truncated")
                    break
                _, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from(
                    f"{endian}HHIII", buf, cur
                )
                try:
                    vn_file_name = read_dynstr(vn_file)
                except ValueError as exc:
                    errors.append(f"DT_VERNEED file: {exc}")
                    break
                versions: list[str] = []
                aux_cur = cur + vn_aux
                for _ in range(min(vn_cnt, 256)):
                    if aux_cur + 16 > len(buf):
                        errors.append("DT_VERNEED aux truncated")
                        break
                    _, _, _, vna_name, vna_next = struct.unpack_from(
                        f"{endian}IHHII", buf, aux_cur
                    )
                    try:
                        versions.append(read_dynstr(vna_name))
                    except ValueError as exc:
                        errors.append(f"DT_VERNEED aux name: {exc}")
                        break
                    if vna_next == 0:
                        break
                    aux_cur += vna_next
                verneed.append({"file": vn_file_name, "versions": versions})
                if vn_next == 0:
                    break
                cur += vn_next

    return {
        "format": "elf64",
        "endian": endian_name,
        "machine": ELF_MACHINES.get(e_machine, f"EM_{e_machine}"),
        "machineId": e_machine,
        "interpreter": interpreter,
        "soname": soname,
        "needed": needed,
        "rpath": rpaths,
        "runpath": runpaths,
        "verneed": verneed,
        "errors": errors,
        "parser": "pure-python",
    }


def detect_and_parse_binary(path: Path, llvm_readobj: str | None = None) -> dict[str, Any]:
    with path.open("rb") as fh:
        head = fh.read(4)
    if head[:2] == b"MZ":
        return parse_pe_imports_with_fallback(path, llvm_readobj=llvm_readobj)
    if head == b"\x7fELF":
        return parse_elf_dynamic(path)
    raise ValueError(f"unsupported binary format for dependency inspection: {path}")


def _is_under_private_root(resolved: str, private_root: str | None) -> bool:
    if not resolved:
        return False
    norm = resolved.replace("\\", "/").lower()
    if "$origin" in norm:
        return True
    if "/lib/agni/" in norm or "/share/agni/" in norm:
        return True
    if private_root:
        pr = private_root.replace("\\", "/").rstrip("/").lower()
        if pr and (norm == pr or norm.startswith(pr + "/")):
            return True
    return False


def classify_dependency(
    policy: dict[str, Any],
    profile: str,
    component: str,
    actual_resolution: str = "",
    *,
    kind: str = "import",
    private_root: str | None = None,
    optional: bool = False,
) -> tuple[str, str]:
    """Classify a dependency as os-baseline, private-bundled, forbidden-ambient, or project-optional.

    Returns (classification, rationale).
    """
    profiles = policy["profiles"]
    if profile not in profiles:
        raise ValueError(f"unknown profile {profile!r}")
    baseline_ref = profiles[profile]["osBaselineRef"]
    baseline = policy["osBaselines"][baseline_ref]
    comp_low = component.lower()
    res_norm = actual_resolution.replace("\\", "/").lower()

    if kind in ("rpath", "runpath"):
        if comp_low.startswith("$origin"):
            return "private-bundled", "origin-relative private search path"
        forbidden_prefixes = [p.replace("\\", "/").lower() for p in baseline.get("forbiddenAmbientPrefixes", [])]
        if WINDOWS_DRIVE_RE.match(component) or any(comp_low.replace("\\", "/").startswith(p) for p in forbidden_prefixes):
            return "forbidden-ambient", f"absolute/ambient {kind} entry leaked into binary"
        sys_dirs = [d.replace("\\", "/").lower() for d in baseline.get("systemLibDirs", [])]
        if any(comp_low.startswith(d) for d in sys_dirs):
            return "os-baseline", f"declared OS library dir in {kind}"
        return "forbidden-ambient", f"undeclared {kind} entry"

    if _is_under_private_root(actual_resolution, private_root):
        return "private-bundled", "resolved inside private toolchain root"

    if baseline["os"] == "Windows":
        vc_forbidden = {name.lower() for name in baseline.get("forbiddenVcRuntimeImports", [])}
        if comp_low in vc_forbidden:
            return "forbidden-ambient", "VC++ redistributable runtime import not guaranteed on clean Windows"
        amb_patterns = [pat.lower() for pat in baseline.get("forbiddenAmbientDllPatterns", [])]
        if any(pat in comp_low for pat in amb_patterns):
            return "forbidden-ambient", "compiler/LLVM runtime resolved outside private bundled root"
        amb_prefixes = [p.replace("\\", "/").lower() for p in baseline.get("forbiddenAmbientPrefixes", [])]
        if res_norm and any(res_norm.startswith(p) for p in amb_prefixes):
            return "forbidden-ambient", "resolved from ambient developer installation"
        allow = {name.lower() for name in baseline.get("systemDllAllowlist", [])}
        api_prefixes = tuple(p.lower() for p in baseline.get("apiSetPrefixes", []))
        if comp_low in allow or comp_low.startswith(api_prefixes):
            return "os-baseline", "declared Windows OS system DLL / API set"
        if optional:
            return "project-optional", "caller-declared optional project dependency"
        return "forbidden-ambient", "undeclared Windows DLL dependency outside OS allowlist"

    # Linux / POSIX ELF
    if kind == "interp":
        expected_interp = profiles[profile].get("interpreter")
        if expected_interp and component == expected_interp:
            return "os-baseline", "declared OS ELF dynamic loader"
        return "forbidden-ambient", f"unexpected ELF interpreter (expected {expected_interp})"

    amb_prefixes = [p.replace("\\", "/").lower() for p in baseline.get("forbiddenAmbientPrefixes", [])]
    if res_norm and any(res_norm.startswith(p) for p in amb_prefixes):
        return "forbidden-ambient", "resolved from ambient developer/builder prefix"
    amb_soname_prefixes = tuple(p.lower() for p in baseline.get("forbiddenAmbientSonamePrefixes", []))
    amb_sonames = {s.lower() for s in baseline.get("forbiddenAmbientSonames", [])}
    if comp_low in amb_sonames or comp_low.startswith(amb_soname_prefixes):
        return "forbidden-ambient", "non-OS runtime/LLVM shared object outside private root"
    allowed = {s.lower() for s in baseline.get("allowedSonames", [])}
    allowed_prefixes = tuple(p.lower() for p in baseline.get("allowedSonamePrefixes", []))
    if comp_low in allowed or comp_low.startswith(allowed_prefixes):
        return "os-baseline", "declared OS glibc/loader runtime library"
    if optional:
        return "project-optional", "caller-declared optional project dependency"
    return "forbidden-ambient", "undeclared ELF shared object outside OS baseline"


def _git_info(repo: Path) -> dict[str, Any]:
    info: dict[str, Any] = {"head": None, "dirty": None, "statusLines": []}
    try:
        head = subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=repo, capture_output=True, text=True, timeout=15
        )
        if head.returncode == 0:
            info["head"] = head.stdout.strip()
        status = subprocess.run(
            ["git", "status", "--short"], cwd=repo, capture_output=True, text=True, timeout=15
        )
        if status.returncode == 0:
            lines = [ln for ln in status.stdout.splitlines() if ln.strip()]
            info["dirty"] = bool(lines)
            info["statusLines"] = lines[:50]
    except (OSError, subprocess.SubprocessError):
        pass
    return info


def generate_inventory(
    *,
    out_dir: Path,
    policy_path: Path = POLICY_PATH,
    host_toolchains_path: Path = HOST_TOOLCHAINS_PATH,
    repo_root: Path = REPO_ROOT,
    target_profile: str | None = None,
    binaries: list[Path] | None = None,
    install_root: Path | None = None,
    archives: list[Path] | None = None,
    mode: str = "provisioned",
    llvm_readobj: str | None = None,
) -> dict[str, Any]:
    policy = load_portable_policy(policy_path)
    host_toolchains = load_host_toolchains(host_toolchains_path)
    host_profile = detect_host_profile()
    profile = target_profile or host_profile
    if profile not in policy["profiles"]:
        raise ValueError(f"unsupported target profile {profile!r}; known: {', '.join(policy['profiles'])}")

    profile_cfg = policy["profiles"][profile]
    release_pin = resolve_profile_llvm_pin(policy, host_toolchains, profile, pin_kind="release")
    local_pin = resolve_profile_llvm_pin(policy, host_toolchains, profile, pin_kind="local")
    llvm_major = release_pin.split(".", 1)[0]

    out_dir.mkdir(parents=True, exist_ok=True)
    rows: list[dict[str, Any]] = []
    inspected_binaries: list[dict[str, Any]] = []
    archive_records: list[dict[str, Any]] = []
    findings: list[str] = []

    for arch_path in archives or []:
        if arch_path.is_file():
            digest, size = sha256_file(arch_path)
            archive_records.append({"path": str(arch_path), "bytes": size, "sha256": digest})

    private_root_str = str(install_root) if install_root else None
    targets_to_inspect: list[Path] = list(binaries or [])
    if install_root and install_root.is_dir():
        bin_dir = install_root / "bin"
        if bin_dir.is_dir():
            for child in sorted(bin_dir.iterdir()):
                if child.is_file() and child not in targets_to_inspect:
                    targets_to_inspect.append(child)

    for bin_path in targets_to_inspect:
        digest, size = sha256_file(bin_path)
        parsed = detect_and_parse_binary(bin_path, llvm_readobj=llvm_readobj)
        inspected_binaries.append({
            "path": str(bin_path),
            "bytes": size,
            "sha256": digest,
            "format": parsed["format"],
            "machine": parsed["machine"],
            "parser": parsed.get("parser", "pure-python"),
            "errors": parsed.get("errors", []),
        })
        src_label = bin_path.name
        if parsed["format"] == "pe":
            for dll in parsed["imports"]:
                cls, why = classify_dependency(policy, profile, dll, private_root=private_root_str)
                rows.append({
                    "operation": "launch",
                    "host": host_profile,
                    "target": profile,
                    "component": dll,
                    "source": src_label,
                    "expected_resolution": "os-baseline" if cls == "os-baseline" else cls,
                    "actual_resolution": f"pe-import:{dll}",
                    "owner": "os" if cls == "os-baseline" else "agni-host" if cls == "private-bundled" else "unowned-ambient",
                    "redistribution_status": "os-supplied" if cls == "os-baseline" else "review-required",
                    "bytes": 0,
                    "evidence": f"{mode}:{parsed['peType']}-import:{why}",
                    "proposed_action": "keep" if cls in ("os-baseline", "private-bundled") else "eliminate-or-bundle-privately",
                })
                if cls == "forbidden-ambient":
                    findings.append(f"{src_label}: forbidden/ambient PE import `{dll}` ({why})")
            for dll in parsed["delayImports"]:
                cls, why = classify_dependency(policy, profile, dll, private_root=private_root_str)
                rows.append({
                    "operation": "delay-load",
                    "host": host_profile,
                    "target": profile,
                    "component": dll,
                    "source": src_label,
                    "expected_resolution": cls,
                    "actual_resolution": f"pe-delay-import:{dll}",
                    "owner": "os" if cls == "os-baseline" else "agni-host" if cls == "private-bundled" else "unowned-ambient",
                    "redistribution_status": "os-supplied" if cls == "os-baseline" else "review-required",
                    "bytes": 0,
                    "evidence": f"{mode}:{parsed['peType']}-delay-import:{why}",
                    "proposed_action": "keep" if cls in ("os-baseline", "private-bundled") else "eliminate-or-bundle-privately",
                })
                if cls == "forbidden-ambient":
                    findings.append(f"{src_label}: forbidden/ambient PE delay-load `{dll}` ({why})")
        elif parsed["format"] == "elf64":
            if parsed.get("interpreter"):
                interp = parsed["interpreter"]
                cls, why = classify_dependency(
                    policy, profile, interp, kind="interp", private_root=private_root_str
                )
                rows.append({
                    "operation": "launch",
                    "host": host_profile,
                    "target": profile,
                    "component": interp,
                    "source": src_label,
                    "expected_resolution": cls,
                    "actual_resolution": f"elf-interp:{interp}",
                    "owner": "os" if cls == "os-baseline" else "unowned-ambient",
                    "redistribution_status": "os-supplied" if cls == "os-baseline" else "review-required",
                    "bytes": 0,
                    "evidence": f"{mode}:PT_INTERP:{why}",
                    "proposed_action": "keep" if cls == "os-baseline" else "fix-interpreter",
                })
                if cls == "forbidden-ambient":
                    findings.append(f"{src_label}: unexpected ELF interpreter `{interp}` ({why})")
            for soname in parsed["needed"]:
                cls, why = classify_dependency(policy, profile, soname, private_root=private_root_str)
                rows.append({
                    "operation": "launch",
                    "host": host_profile,
                    "target": profile,
                    "component": soname,
                    "source": src_label,
                    "expected_resolution": cls,
                    "actual_resolution": f"elf-needed:{soname}",
                    "owner": "os" if cls == "os-baseline" else "agni-host" if cls == "private-bundled" else "unowned-ambient",
                    "redistribution_status": "os-supplied" if cls == "os-baseline" else "review-required",
                    "bytes": 0,
                    "evidence": f"{mode}:DT_NEEDED:{why}",
                    "proposed_action": "keep" if cls in ("os-baseline", "private-bundled") else "eliminate-or-bundle-privately",
                })
                if cls == "forbidden-ambient":
                    findings.append(f"{src_label}: forbidden/ambient DT_NEEDED `{soname}` ({why})")
            for kind_key, tag in (("rpath", "DT_RPATH"), ("runpath", "DT_RUNPATH")):
                for entry in parsed[kind_key]:
                    cls, why = classify_dependency(
                        policy, profile, entry, kind=kind_key, private_root=private_root_str
                    )
                    rows.append({
                        "operation": "launch",
                        "host": host_profile,
                        "target": profile,
                        "component": entry,
                        "source": src_label,
                        "expected_resolution": cls,
                        "actual_resolution": f"{tag}:{entry}",
                        "owner": "agni-host" if cls == "private-bundled" else "unowned-ambient",
                        "redistribution_status": "bundled" if cls == "private-bundled" else "not-redistributable",
                        "bytes": 0,
                        "evidence": f"{mode}:{tag}:{why}",
                        "proposed_action": "keep" if cls == "private-bundled" else "replace-with-origin-relative",
                    })
                    if cls == "forbidden-ambient":
                        findings.append(f"{src_label}: forbidden {tag} `{entry}` ({why})")

    # Policy-declared host tool roles for the target profile
    is_windows_profile = profile.startswith("windows-")
    all_roles = list(profile_cfg["requiredHostToolRoles"]) + list(profile_cfg["optionalHostToolRoles"])
    for role in all_roles:
        rcfg = policy["hostToolRoles"][role]
        template = rcfg["bundledPathWindows"] if is_windows_profile else rcfg["bundledPathLinux"]
        rel_path = template.format(llvm_major=llvm_major)
        actual = "absent"
        role_bytes = 0
        if install_root:
            candidate = install_root / rel_path
            if candidate.exists():
                actual = str(candidate)
                if candidate.is_file():
                    role_bytes = candidate.stat().st_size
        rows.append({
            "operation": ",".join(rcfg["requiredFor"]),
            "host": host_profile,
            "target": profile,
            "component": f"host-tool:{role}",
            "source": f"cmake/PortableToolchains.json#hostToolRoles.{role}",
            "expected_resolution": "private-bundled",
            "actual_resolution": actual,
            "owner": "agni-host",
            "redistribution_status": "bundled-llvm-license-review",
            "bytes": role_bytes,
            "evidence": f"policy-role:override={rcfg['overrideEnv'] or 'none'}:path={rel_path}",
            "proposed_action": "bundle-private-tool",
        })

    # All 11 vendored C providers (12 static archives)
    total_vendor_archives = 0
    for vendor_name in sorted(policy["vendors"]):
        v = policy["vendors"][vendor_name]
        total_vendor_archives += len(v["archives"])
        rows.append({
            "operation": "link-vendor",
            "host": host_profile,
            "target": profile,
            "component": f"vendor:{vendor_name}@{v['version']}",
            "source": v["manifestPath"],
            "expected_resolution": "private-bundled",
            "actual_resolution": ";".join(v["archives"]),
            "owner": "agni-stdlib-vendor",
            "redistribution_status": v["redistributionStatus"],
            "bytes": v["maxBytes"],
            "evidence": f"license={v['license']};sha256={v['sha256']};deps={','.join(v['deps']) or 'none'}",
            "proposed_action": "rebuild-per-target-and-include-notice",
        })

    policy_sha, policy_bytes = sha256_file(policy_path)
    ht_sha, ht_bytes = sha256_file(host_toolchains_path)

    inputs = {
        "schema": 1,
        "generatedAt": datetime.now(timezone.utc).isoformat(),
        "mode": mode,
        "host": {
            "profile": host_profile,
            "os": platform.system(),
            "release": platform.release(),
            "arch": platform.machine(),
            "python": platform.python_version(),
        },
        "targetProfile": profile,
        "git": _git_info(repo_root),
        "policy": {
            "path": str(policy_path),
            "schema": policy["schema"],
            "sha256": policy_sha,
            "bytes": policy_bytes,
        },
        "hostToolchains": {
            "path": str(host_toolchains_path),
            "sha256": ht_sha,
            "bytes": ht_bytes,
            "resolvedReleaseLlvm": release_pin,
            "resolvedLocalLlvm": local_pin,
        },
        "archives": archive_records,
        "inspectedBinaries": inspected_binaries,
        "vendors": {
            "providerCount": len(policy["vendors"]),
            "archiveCount": total_vendor_archives,
        },
    }

    inputs_path = out_dir / "inputs.json"
    csv_path = out_dir / "dependencies.csv"
    compat_path = out_dir / "compatibility.md"

    import json
    inputs_path.write_text(json.dumps(inputs, indent=2, sort_keys=False) + "\n", encoding="utf-8")

    with csv_path.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=CSV_COLUMNS)
        writer.writeheader()
        for row in rows:
            writer.writerow(row)

    counts = {"os-baseline": 0, "private-bundled": 0, "forbidden-ambient": 0, "project-optional": 0}
    for row in rows:
        key = row["expected_resolution"]
        if key in counts:
            counts[key] += 1

    lines = [
        f"# Baseline Compatibility Report ({profile})",
        "",
        f"- Generated: `{inputs['generatedAt']}`",
        f"- Mode: `{mode}`",
        f"- Host: `{host_profile}` ({inputs['host']['os']} {inputs['host']['release']}, Python {inputs['host']['python']})",
        f"- Git HEAD: `{inputs['git']['head'] or 'unknown'}` (dirty: `{inputs['git']['dirty']}`)",
        f"- LLVM release pin (from HostToolchains.json): `{release_pin}`",
        f"- LLVM local pin (from HostToolchains.json): `{local_pin}`",
        f"- Inspected binaries: `{len(inspected_binaries)}`",
        f"- Vendored C providers: `{len(policy['vendors'])}` ({total_vendor_archives} static archives)",
        "",
        "## Classification Summary",
        "",
        "| Class | Count |",
        "|---|---|",
    ]
    for cls, cnt in counts.items():
        lines.append(f"| `{cls}` | {cnt} |")
    lines.extend(["", "## Forbidden / Ambient Findings", ""])
    if findings:
        for item in findings:
            lines.append(f"- {item}")
    else:
        lines.append("- None observed in inspected inputs.")
    lines.extend([
        "",
        "## Reference Notes",
        "",
        f"- Profile disposition: `{profile_cfg['disposition']}` (experimental: `{profile_cfg['experimental']}`)",
        f"- Triple: `{profile_cfg['triple']}` / linkFlavor: `{profile_cfg['linkFlavor']}`",
        f"- Archive pattern: `{profile_cfg['archivePattern']}`",
        "",
    ])
    compat_path.write_text("\n".join(lines), encoding="utf-8")

    return {
        "inputsPath": str(inputs_path),
        "csvPath": str(csv_path),
        "compatibilityPath": str(compat_path),
        "counts": counts,
        "findings": findings,
        "rowCount": len(rows),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="output directory (e.g. baseline)")
    parser.add_argument("--policy", type=Path, default=POLICY_PATH, help="path to PortableToolchains.json")
    parser.add_argument(
        "--host-toolchains",
        type=Path,
        default=HOST_TOOLCHAINS_PATH,
        help="path to HostToolchains.json",
    )
    parser.add_argument("--repo", type=Path, default=REPO_ROOT, help="repository root for git info")
    parser.add_argument("--target", default=None, help="target profile name")
    parser.add_argument("--binary", type=Path, action="append", default=[], help="PE/ELF binary to inspect")
    parser.add_argument("--root", type=Path, default=None, help="staged toolchain root directory")
    parser.add_argument("--archive", type=Path, action="append", default=[], help="release archive to hash")
    parser.add_argument("--mode", choices=("clean", "provisioned"), default="provisioned")
    parser.add_argument("--llvm-readobj", default=None, help="optional llvm-readobj fallback executable")
    args = parser.parse_args(argv)
    try:
        summary = generate_inventory(
            out_dir=args.out,
            policy_path=args.policy,
            host_toolchains_path=args.host_toolchains,
            repo_root=args.repo,
            target_profile=args.target,
            binaries=args.binary,
            install_root=args.root,
            archives=args.archive,
            mode=args.mode,
            llvm_readobj=args.llvm_readobj,
        )
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"inventory: error: {exc}", file=sys.stderr)
        return 1
    print(f"inventory: wrote {summary['rowCount']} rows to {summary['csvPath']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
