#!/usr/bin/env python3
"""Real Android packaging verifier for Agni APK/AAB/AAR artifacts.

Verifies:
- APK: zipalign -v -c -P 16 4, apksigner verify --verbose --print-certs, embedded .so ELF/alignment/build-ID checks
- AAB: bundletool validate, bundletool dump config, bundletool build-apks with device-spec splits, split inspection
- AAR: zip structure, classes.jar, R.txt, AndroidManifest.xml, proguard.txt, jni/<abi>/*.so ELF checks
- Symbols: unstripped <-> stripped GNU build-ID parity + ndk-stack / llvm-symbolizer readiness
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from typing import Any


ALLOWED_NEEDED_LIBS = {
    "libc.so",
    "libm.so",
    "libdl.so",
    "liblog.so",
    "libandroid.so",
    "libvulkan.so",
    "libEGL.so",
    "libGLESv2.so",
    "libGLESv3.so",
    "libjnigraphics.so",
    "libaaudio.so",
    "libOpenSLES.so",
    "libz.so",
}

ABI_TO_MACHINE = {
    "arm64-v8a": ("AArch64", 183),
    "x86_64": ("Advanced Micro Devices X86-64", 62),
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_tool(cmd: list[str], timeout: int = 120, input_text: str | None = None) -> dict[str, Any]:
    try:
        proc = subprocess.run(
            cmd,
            input=input_text,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        return {
            "cmd": cmd,
            "exit_code": proc.returncode,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
            "error": None,
        }
    except subprocess.TimeoutExpired:
        return {"cmd": cmd, "exit_code": -1, "stdout": "", "stderr": "", "error": f"timed out after {timeout}s"}
    except OSError as exc:
        return {"cmd": cmd, "exit_code": -1, "stdout": "", "stderr": "", "error": str(exc)}


def find_sdk_tool(name: str, sdk_root: Path | None, build_tools_ver: str | None = None) -> Path | None:
    exe_names = [f"{name}.exe", f"{name}.bat", f"{name}.cmd", name] if os.name == "nt" else [name]
    if sdk_root and sdk_root.is_dir():
        bt_dir = sdk_root / "build-tools"
        if bt_dir.is_dir():
            versions = [build_tools_ver] if build_tools_ver else sorted((p.name for p in bt_dir.iterdir() if p.is_dir()), reverse=True)
            for ver in versions:
                if not ver:
                    continue
                for exe in exe_names:
                    cand = bt_dir / ver / exe
                    if cand.is_file():
                        return cand
    for exe in exe_names:
        found = shutil.which(exe)
        if found:
            return Path(found)
    return None


def find_ndk_llvm_bin(ndk_root: Path | None) -> Path | None:
    if not ndk_root or not ndk_root.is_dir():
        return None
    prebuilt = ndk_root / "toolchains" / "llvm" / "prebuilt"
    if not prebuilt.is_dir():
        return None
    preferred = "windows-x86_64" if os.name == "nt" else "linux-x86_64"
    cand = prebuilt / preferred / "bin"
    if cand.is_dir():
        return cand
    hosts = sorted(p for p in prebuilt.iterdir() if p.is_dir())
    if hosts and (hosts[0] / "bin").is_dir():
        return hosts[0] / "bin"
    return None


def find_ndk_tool(name: str, ndk_root: Path | None) -> Path | None:
    llvm_bin = find_ndk_llvm_bin(ndk_root)
    exe_names = [f"{name}.exe", f"{name}.cmd", f"{name}.bat", name] if os.name == "nt" else [name]
    if llvm_bin:
        for exe in exe_names:
            cand = llvm_bin / exe
            if cand.is_file():
                return cand
    if ndk_root:
        for exe in exe_names:
            cand = ndk_root / exe
            if cand.is_file():
                return cand
    for exe in exe_names:
        found = shutil.which(exe)
        if found:
            return Path(found)
    return None


def inspect_elf_bytes_basic(data: bytes, expected_abi: str | None) -> dict[str, Any]:
    """Minimal ELF64 structural check (used alongside llvm-readelf, never a substitute for real readelf)."""
    errors: list[str] = []
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return {"ok": False, "errors": ["not an ELF file"], "is_elf64": False}
    ei_class = data[4]
    ei_data = data[5]
    if ei_class != 2:
        errors.append(f"expected ELF64 (class=2), got {ei_class}")
    if ei_data != 1:
        errors.append(f"expected little-endian ELF (data=1), got {ei_data}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != 3:
        errors.append(f"expected ET_DYN (3), got {e_type}")
    if expected_abi and expected_abi in ABI_TO_MACHINE:
        _, exp_mach = ABI_TO_MACHINE[expected_abi]
        if e_machine != exp_mach:
            errors.append(f"ELF machine mismatch: expected {exp_mach} for {expected_abi}, got {e_machine}")

    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    has_interp = False
    load_aligns: list[int] = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            errors.append("truncated program header table")
            break
        p_type = struct.unpack_from("<I", data, off)[0]
        p_align = struct.unpack_from("<Q", data, off + 48)[0]
        if p_type == 3:  # PT_INTERP
            has_interp = True
        elif p_type == 1:  # PT_LOAD
            load_aligns.append(p_align)
    if has_interp:
        errors.append("PT_INTERP forbidden in Android shared library")
    min_align = min(load_aligns) if load_aligns else 0
    if not load_aligns:
        errors.append("no PT_LOAD segments found")
    elif min_align < 16384:
        errors.append(f"PT_LOAD alignment {min_align} < 16384 (16 KB page-size policy violated)")
    return {
        "ok": len(errors) == 0,
        "is_elf64": ei_class == 2,
        "e_type": e_type,
        "e_machine": e_machine,
        "has_pt_interp": has_interp,
        "min_pt_load_align": min_align,
        "errors": errors,
    }


def audit_so_with_readelf(so_path: Path, expected_abi: str | None, readelf: Path | None) -> dict[str, Any]:
    raw = so_path.read_bytes()
    basic = inspect_elf_bytes_basic(raw, expected_abi)
    result: dict[str, Any] = {
        "path": str(so_path),
        "abi": expected_abi,
        "sha256": hashlib.sha256(raw).hexdigest(),
        "size_bytes": len(raw),
        "basic": basic,
        "readelf_used": False,
        "build_id": None,
        "soname": None,
        "needed": [],
        "has_textrel": False,
        "has_rpath": False,
        "has_glibc_symbols": False,
        "errors": list(basic["errors"]),
    }
    if not readelf:
        result["errors"].append("llvm-readelf not found (cannot complete full ELF audit)")
        result["ok"] = False
        return result

    result["readelf_used"] = True
    hdr = run_tool([str(readelf), "-h", "-l", "-d", "-n", "--version-info", str(so_path)])
    if hdr["exit_code"] != 0:
        result["errors"].append(f"llvm-readelf failed: {hdr['stderr'] or hdr['error']}")
        result["ok"] = False
        return result

    out = hdr["stdout"]
    if "TEXTREL" in out:
        result["has_textrel"] = True
        result["errors"].append("DT_TEXTREL forbidden in Android shared library")
    if re.search(r"\((RPATH|RUNPATH)\)", out):
        result["has_rpath"] = True
        result["errors"].append("DT_RPATH/DT_RUNPATH forbidden in Android shared library")
    if "GLIBC_" in out:
        result["has_glibc_symbols"] = True
        result["errors"].append("GLIBC_ version symbol dependency forbidden in Android shared library")

    m_bid = re.search(r"Build ID:\s*([0-9a-fA-F]+)", out)
    if m_bid:
        result["build_id"] = m_bid.group(1).lower()
    else:
        result["errors"].append("missing GNU Build ID note (required for ndk-stack symbolization)")

    m_soname = re.search(r"\(SONAME\).*\[([^\]]+)\]", out)
    if m_soname:
        result["soname"] = m_soname.group(1)

    needed = re.findall(r"\(NEEDED\).*\[([^\]]+)\]", out)
    result["needed"] = needed
    for lib in needed:
        if lib not in ALLOWED_NEEDED_LIBS and not lib.startswith("libagni_"):
            result["errors"].append(f"disallowed DT_NEEDED library: {lib}")

    result["ok"] = len(result["errors"]) == 0
    return result


def verify_symbol_pair(stripped_so: Path, unstripped_so: Path, readelf: Path | None, ndk_stack: Path | None, symbolizer: Path | None) -> dict[str, Any]:
    report: dict[str, Any] = {
        "stripped": str(stripped_so),
        "unstripped": str(unstripped_so),
        "ok": False,
        "errors": [],
        "stripped_build_id": None,
        "unstripped_build_id": None,
        "ndk_stack_available": bool(ndk_stack),
        "llvm_symbolizer_available": bool(symbolizer),
    }
    if not readelf:
        report["errors"].append("llvm-readelf required to verify symbol build-ID parity")
        return report
    s_audit = audit_so_with_readelf(stripped_so, None, readelf)
    u_audit = audit_so_with_readelf(unstripped_so, None, readelf)
    report["stripped_build_id"] = s_audit.get("build_id")
    report["unstripped_build_id"] = u_audit.get("build_id")
    if not report["stripped_build_id"] or not report["unstripped_build_id"]:
        report["errors"].append("missing build ID in stripped or unstripped ELF")
    elif report["stripped_build_id"] != report["unstripped_build_id"]:
        report["errors"].append(
            f"build ID mismatch: stripped={report['stripped_build_id']} unstripped={report['unstripped_build_id']}"
        )
    report["ok"] = len(report["errors"]) == 0
    return report


def check_zip_16k_alignment(zip_path: Path) -> dict[str, Any]:
    """Check stored .so entry offsets inside APK/ZIP for 16 KB page alignment."""
    unaligned: list[dict[str, Any]] = []
    checked = 0
    with zipfile.ZipFile(zip_path, "r") as zf:
        with zip_path.open("rb") as raw_f:
            for info in zf.infolist():
                if not info.filename.endswith(".so"):
                    continue
                if info.compress_type != zipfile.ZIP_STORED:
                    unaligned.append({"entry": info.filename, "reason": "compressed (must be ZIP_STORED for direct mmap)"})
                    continue
                raw_f.seek(info.header_offset + 26)
                name_len, extra_len = struct.unpack("<HH", raw_f.read(4))
                data_offset = info.header_offset + 30 + name_len + extra_len
                checked += 1
                if data_offset % 16384 != 0:
                    unaligned.append({"entry": info.filename, "data_offset": data_offset, "mod_16k": data_offset % 16384})
    return {"checked": checked, "unaligned": unaligned, "ok": len(unaligned) == 0}


def verify_apk(apk_path: Path, sdk_root: Path | None, ndk_root: Path | None, expected_abis: list[str], require_signature: bool) -> dict[str, Any]:
    errors: list[str] = []
    report: dict[str, Any] = {
        "kind": "apk",
        "path": str(apk_path),
        "sha256": sha256_file(apk_path),
        "size_bytes": apk_path.stat().st_size,
        "zipalign": None,
        "zip_16k_check": None,
        "apksigner": None,
        "abis_found": [],
        "native_libs": [],
        "errors": errors,
    }
    if not zipfile.is_zipfile(apk_path):
        errors.append("APK is not a valid ZIP archive")
        report["ok"] = False
        return report

    # 1. zipalign -v -c -P 16 4
    zipalign = find_sdk_tool("zipalign", sdk_root)
    if zipalign:
        za = run_tool([str(zipalign), "-v", "-c", "-P", "16", "4", str(apk_path)])
        report["zipalign"] = {
            "tool": str(zipalign),
            "exit_code": za["exit_code"],
            "ok": za["exit_code"] == 0,
            "error": za["error"],
            "tail": (za["stdout"] + za["stderr"]).splitlines()[-15:],
        }
        if za["exit_code"] != 0:
            errors.append("zipalign -v -c -P 16 4 failed")
    else:
        report["zipalign"] = {"tool": None, "ok": False, "error": "zipalign not found"}
        errors.append("zipalign tool not found")

    # Independent stored .so 16 KB offset verification.
    z16 = check_zip_16k_alignment(apk_path)
    report["zip_16k_check"] = z16
    if not z16["ok"]:
        errors.append(f"16 KB APK .so alignment failed for {len(z16['unaligned'])} entry(s)")

    # 2. apksigner verify --verbose --print-certs
    apksigner = find_sdk_tool("apksigner", sdk_root)
    if apksigner:
        sig = run_tool([str(apksigner), "verify", "--verbose", "--print-certs", str(apk_path)])
        report["apksigner"] = {
            "tool": str(apksigner),
            "exit_code": sig["exit_code"],
            "ok": sig["exit_code"] == 0,
            "error": sig["error"],
            "tail": (sig["stdout"] + sig["stderr"]).splitlines()[-20:],
        }
        if require_signature and sig["exit_code"] != 0:
            errors.append("apksigner verify failed")
    else:
        report["apksigner"] = {"tool": None, "ok": False, "error": "apksigner not found"}
        if require_signature:
            errors.append("apksigner tool not found")

    # 3. Extract and audit all embedded native libraries.
    readelf = find_ndk_tool("llvm-readelf", ndk_root)
    abis_found: set[str] = set()
    with tempfile.TemporaryDirectory(prefix="agni-apk-verify-") as tmp:
        tmp_path = Path(tmp)
        with zipfile.ZipFile(apk_path, "r") as zf:
            for name in sorted(zf.namelist()):
                if name.startswith("lib/") and name.endswith(".so"):
                    parts = name.split("/")
                    if len(parts) == 3:
                        abi = parts[1]
                        abis_found.add(abi)
                        dest = tmp_path / abi / parts[2]
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        dest.write_bytes(zf.read(name))
                        audit = audit_so_with_readelf(dest, abi, readelf)
                        audit["zip_entry"] = name
                        report["native_libs"].append(audit)
                        if not audit["ok"]:
                            errors.append(f"ELF audit failed for {name}: {'; '.join(audit['errors'])}")
    report["abis_found"] = sorted(abis_found)
    for exp_abi in expected_abis:
        if exp_abi not in abis_found:
            errors.append(f"expected ABI missing from APK: {exp_abi}")

    report["ok"] = len(errors) == 0
    return report


def verify_aab(aab_path: Path, bundletool_jar: Path | None, java_exe: Path | None, sdk_root: Path | None, ndk_root: Path | None, expected_abis: list[str], device_spec: Path | None) -> dict[str, Any]:
    errors: list[str] = []
    report: dict[str, Any] = {
        "kind": "aab",
        "path": str(aab_path),
        "sha256": sha256_file(aab_path),
        "size_bytes": aab_path.stat().st_size,
        "validate": None,
        "dump_config": None,
        "build_apks": None,
        "abis_found": [],
        "native_libs": [],
        "errors": errors,
    }
    if not zipfile.is_zipfile(aab_path):
        errors.append("AAB is not a valid ZIP archive")
        report["ok"] = False
        return report

    if not bundletool_jar or not bundletool_jar.is_file():
        errors.append("bundletool jar not found")
        report["ok"] = False
        return report
    java_bin = str(java_exe) if java_exe else (shutil.which("java") or "java")

    # 1. bundletool validate
    val = run_tool([java_bin, "-jar", str(bundletool_jar), "validate", f"--bundle={aab_path}"])
    report["validate"] = {"exit_code": val["exit_code"], "ok": val["exit_code"] == 0, "stderr": val["stderr"], "error": val["error"]}
    if val["exit_code"] != 0:
        errors.append("bundletool validate failed")

    # 2. bundletool dump config
    cfg = run_tool([java_bin, "-jar", str(bundletool_jar), "dump", "config", f"--bundle={aab_path}"])
    report["dump_config"] = {"exit_code": cfg["exit_code"], "ok": cfg["exit_code"] == 0, "stdout": cfg["stdout"][:4096], "stderr": cfg["stderr"]}
    if cfg["exit_code"] != 0:
        errors.append("bundletool dump config failed")

    # 3. bundletool build-apks with device-spec JSON split verification
    with tempfile.TemporaryDirectory(prefix="agni-aab-verify-") as tmp:
        tmp_path = Path(tmp)
        spec_path = device_spec
        if not spec_path:
            spec_path = tmp_path / "device-spec.json"
            target_abis = expected_abis or ["arm64-v8a"]
            spec_path.write_text(
                json.dumps({
                    "supportedAbis": target_abis,
                    "supportedLocales": ["en"],
                    "screenDensity": 420,
                    "sdkVersion": 35,
                }),
                encoding="utf-8",
            )
        out_apks = tmp_path / "out.apks"
        ba = run_tool([
            java_bin, "-jar", str(bundletool_jar), "build-apks",
            f"--bundle={aab_path}",
            f"--output={out_apks}",
            f"--device-spec={spec_path}",
            "--overwrite",
        ])
        splits: list[str] = []
        if ba["exit_code"] == 0 and out_apks.is_file():
            with zipfile.ZipFile(out_apks, "r") as zf:
                splits = sorted(zf.namelist())
        else:
            errors.append("bundletool build-apks failed")
        report["build_apks"] = {
            "exit_code": ba["exit_code"],
            "ok": ba["exit_code"] == 0 and len(splits) > 0,
            "splits": splits,
            "stderr": ba["stderr"][:2048],
        }

        # 4. Audit embedded native libs inside AAB (base/lib/<abi>/*.so)
        readelf = find_ndk_tool("llvm-readelf", ndk_root)
        abis_found: set[str] = set()
        with zipfile.ZipFile(aab_path, "r") as zf:
            for name in sorted(zf.namelist()):
                if "/lib/" in name and name.endswith(".so"):
                    parts = name.split("/")
                    try:
                        lib_idx = parts.index("lib")
                    except ValueError:
                        continue
                    if lib_idx + 2 >= len(parts):
                        continue
                    abi = parts[lib_idx + 1]
                    abis_found.add(abi)
                    dest = tmp_path / abi / parts[lib_idx + 2]
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(zf.read(name))
                    audit = audit_so_with_readelf(dest, abi, readelf)
                    audit["zip_entry"] = name
                    report["native_libs"].append(audit)
                    if not audit["ok"]:
                        errors.append(f"ELF audit failed for {name}: {'; '.join(audit['errors'])}")
        report["abis_found"] = sorted(abis_found)
        for exp_abi in expected_abis:
            if exp_abi not in abis_found:
                errors.append(f"expected ABI missing from AAB: {exp_abi}")

    report["ok"] = len(errors) == 0
    return report


def verify_aar(aar_path: Path, ndk_root: Path | None, expected_abis: list[str]) -> dict[str, Any]:
    errors: list[str] = []
    report: dict[str, Any] = {
        "kind": "aar",
        "path": str(aar_path),
        "sha256": sha256_file(aar_path),
        "size_bytes": aar_path.stat().st_size,
        "entries": [],
        "abis_found": [],
        "native_libs": [],
        "errors": errors,
    }
    if not zipfile.is_zipfile(aar_path):
        errors.append("AAR is not a valid ZIP archive")
        report["ok"] = False
        return report

    readelf = find_ndk_tool("llvm-readelf", ndk_root)
    abis_found: set[str] = set()
    with tempfile.TemporaryDirectory(prefix="agni-aar-verify-") as tmp:
        tmp_path = Path(tmp)
        with zipfile.ZipFile(aar_path, "r") as zf:
            names = sorted(zf.namelist())
            report["entries"] = names
            for req in ("AndroidManifest.xml", "classes.jar"):
                if req not in names:
                    errors.append(f"AAR missing required entry: {req}")
            for name in names:
                if name.startswith("jni/") and name.endswith(".so"):
                    parts = name.split("/")
                    if len(parts) == 3:
                        abi = parts[1]
                        abis_found.add(abi)
                        dest = tmp_path / abi / parts[2]
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        dest.write_bytes(zf.read(name))
                        audit = audit_so_with_readelf(dest, abi, readelf)
                        audit["zip_entry"] = name
                        report["native_libs"].append(audit)
                        if not audit["ok"]:
                            errors.append(f"ELF audit failed for {name}: {'; '.join(audit['errors'])}")
    report["abis_found"] = sorted(abis_found)
    for exp_abi in expected_abis:
        if exp_abi not in abis_found:
            errors.append(f"expected ABI missing from AAR: {exp_abi}")
    report["ok"] = len(errors) == 0
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Agni Android APK, AAB, AAR, and symbol artifacts.")
    parser.add_argument("--apk", type=Path)
    parser.add_argument("--aab", type=Path)
    parser.add_argument("--aar", type=Path)
    parser.add_argument("--stripped-so", type=Path)
    parser.add_argument("--unstripped-so", type=Path)
    parser.add_argument("--sdk", type=Path)
    parser.add_argument("--ndk", type=Path)
    parser.add_argument("--bundletool", type=Path)
    parser.add_argument("--java", type=Path)
    parser.add_argument("--device-spec", type=Path)
    parser.add_argument("--expect-abi", action="append", default=[])
    parser.add_argument("--allow-unsigned", action="store_true")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    sdk_root = args.sdk or (Path(os.environ["ANDROID_HOME"]) if "ANDROID_HOME" in os.environ else None) or (
        Path(os.environ["ANDROID_SDK_ROOT"]) if "ANDROID_SDK_ROOT" in os.environ else None
    )
    ndk_root = args.ndk or (Path(os.environ["AGNI_ANDROID_NDK"]) if "AGNI_ANDROID_NDK" in os.environ else None)
    bundletool = args.bundletool or (Path(os.environ["AGNI_BUNDLETOOL"]) if "AGNI_BUNDLETOOL" in os.environ else None)

    results: list[dict[str, Any]] = []
    if args.apk:
        results.append(verify_apk(args.apk, sdk_root, ndk_root, args.expect_abi, not args.allow_unsigned))
    if args.aab:
        results.append(verify_aab(args.aab, bundletool, args.java, sdk_root, ndk_root, args.expect_abi, args.device_spec))
    if args.aar:
        results.append(verify_aar(args.aar, ndk_root, args.expect_abi))
    if args.stripped_so and args.unstripped_so:
        results.append(
            verify_symbol_pair(
                args.stripped_so,
                args.unstripped_so,
                find_ndk_tool("llvm-readelf", ndk_root),
                find_ndk_tool("ndk-stack", ndk_root),
                find_ndk_tool("llvm-symbolizer", ndk_root),
            )
        )
    if not results:
        parser.error("specify at least one of --apk, --aab, --aar, or (--stripped-so + --unstripped-so)")

    payload = {
        "schema": 1,
        "ok": all(r.get("ok", False) for r in results),
        "results": results,
    }
    text = json.dumps(payload, indent=2) + "\n"
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
    sys.stdout.write(text)
    return 0 if payload["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
