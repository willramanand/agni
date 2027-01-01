#!/usr/bin/env python3
"""Build, ELF-audit, disassembly-verify, and optionally run Android ABI/page-size/Vulkan probes."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
from typing import Any

DEFAULT_NDK = pathlib.Path(r"C:\repos\android-work\state\sdk\ndk\30.0.16248370")
ABIS = [
    ("arm64-v8a", "aarch64-linux-android28", "AArch64"),
    ("x86_64", "x86_64-linux-android28", "Advanced Micro Devices X86-64"),
]


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str], *, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, text=True, capture_output=True, check=check)


def audit_elf(llvm_bin: pathlib.Path, elf: pathlib.Path, expected_machine: str) -> dict[str, Any]:
    readelf = str(llvm_bin / "llvm-readelf.exe")
    nm = str(llvm_bin / "llvm-nm.exe")
    hdr = run([readelf, "-h", str(elf)]).stdout
    phdr = run([readelf, "-l", str(elf)]).stdout
    dyn = run([readelf, "-d", str(elf)]).stdout
    syms = run([nm, "-u", str(elf)], check=False).stdout

    machine_ok = expected_machine in hdr
    elf64_ok = "ELF64" in hdr
    no_glibc = "GLIBC_" not in syms and "GLIBC_" not in dyn
    no_textrel = "TEXTREL" not in dyn

    needed = re.findall(r"Shared library: \[([^\]]+)\]", dyn)
    # Check every PT_LOAD segment has Align >= 0x4000 (16 KB)
    load_aligns: list[int] = []
    lines = phdr.splitlines()
    for i, line in enumerate(lines):
        if line.strip().startswith("LOAD "):
            tokens = line.split()
            align_tok = tokens[-1]
            if not align_tok.startswith("0x") and i + 1 < len(lines):
                align_tok = lines[i + 1].split()[-1]
            if align_tok.startswith("0x"):
                load_aligns.append(int(align_tok, 16))
    align_16k_ok = bool(load_aligns) and all(a >= 0x4000 for a in load_aligns)

    return {
        "file": elf.name,
        "bytes": elf.stat().st_size,
        "sha256": sha256_file(elf),
        "elf64": elf64_ok,
        "machine_match": machine_ok,
        "no_glibc": no_glibc,
        "no_textrel": no_textrel,
        "dt_needed": needed,
        "pt_load_aligns": [hex(a) for a in load_aligns],
        "align_16kb_ok": align_16k_ok,
        "passed": elf64_ok and machine_ok and no_glibc and no_textrel and align_16k_ok,
    }


def check_arm64_x18_clean(llvm_bin: pathlib.Path, elf: pathlib.Path) -> dict[str, Any]:
    objdump = str(llvm_bin / "llvm-objdump.exe")
    dis = run([objdump, "-d", str(elf)]).stdout
    # Check user probe functions specifically for any x18/w18 register reference
    fn_hits: list[str] = []
    current_fn = ""
    for line in dis.splitlines():
        m = re.match(r"^[0-9a-f]+\s+<([^>]+)>:$", line.strip())
        if m:
            current_fn = m.group(1)
            continue
        if current_fn.startswith("agni_probe_") and re.search(r"\b[xw]18\b", line):
            fn_hits.append(f"{current_fn}: {line.strip()}")
    return {
        "checked_prefix": "agni_probe_",
        "x18_hits": fn_hits,
        "passed": len(fn_hits) == 0,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ndk", type=pathlib.Path, default=DEFAULT_NDK)
    parser.add_argument("--out-dir", type=pathlib.Path, required=True)
    parser.add_argument("--report", type=pathlib.Path, required=True)
    parser.add_argument("--host-clang", type=pathlib.Path, default=pathlib.Path(r"C:\Program Files\LLVM\bin\clang.exe"))
    parser.add_argument("--adb", type=pathlib.Path, default=None)
    parser.add_argument("--serial", type=str, default=None)
    parser.add_argument("--inject-negative-control", action="store_true")
    args = parser.parse_args()

    probes_dir = pathlib.Path(__file__).resolve().parent
    llvm_bin = args.ndk / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin"
    clang = str(llvm_bin / "clang.exe")
    args.out_dir.mkdir(parents=True, exist_ok=True)

    report: dict[str, Any] = {
        "schema": 1,
        "ndk": str(args.ndk),
        "probes": {},
        "host_self_tests": {},
        "negative_controls": {},
        "device_runs": {},
    }

    all_ok = True

    for abi, target, machine in ABIS:
        abi_out = args.out_dir / abi
        abi_out.mkdir(parents=True, exist_ok=True)
        abi_report: dict[str, Any] = {}
        common_flags = [
            f"--target={target}",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIE",
            "-pie",
            "-Wl,-z,max-page-size=16384",
            "-Wl,--build-id=sha1",
        ]
        if abi == "arm64-v8a":
            common_flags.append("-ffixed-x18")

        for probe_name, extra_libs in [
            ("abi_probe", []),
            ("page_size_probe", []),
            ("vulkan_probe", ["-lvulkan"]),
        ]:
            src = probes_dir / f"{probe_name}.c"
            out_bin = abi_out / probe_name
            cmd = [clang, *common_flags, str(src), *extra_libs, "-o", str(out_bin)]
            proc = run(cmd, check=False)
            if proc.returncode != 0:
                abi_report[probe_name] = {
                    "compile_ok": False,
                    "stderr": proc.stderr.strip(),
                    "passed": False,
                }
                all_ok = False
                continue
            audit = audit_elf(llvm_bin, out_bin, machine)
            audit["compile_ok"] = True
            if abi == "arm64-v8a" and probe_name == "abi_probe":
                x18 = check_arm64_x18_clean(llvm_bin, out_bin)
                audit["x18_check"] = x18
                audit["passed"] = audit["passed"] and x18["passed"]
            abi_report[probe_name] = audit
            all_ok = all_ok and audit["passed"]

        report["probes"][abi] = abi_report

    # Host Vulkan capability self-test (proves non-short-circuit missing feature reporting)
    vk_self_bin = args.out_dir / "vulkan_probe_selftest.exe"
    vk_compile = run([
        str(args.host_clang),
        "-DPROBE_SELF_TEST_ONLY",
        "-O2",
        "-Wall",
        "-Wextra",
        str(probes_dir / "vulkan_probe.c"),
        "-o",
        str(vk_self_bin),
    ], check=False)
    if vk_compile.returncode == 0:
        vk_run = run([str(vk_self_bin), "--self-test"], check=False)
        parsed = json.loads(vk_run.stdout) if vk_run.stdout.strip().startswith("{") else {}
        passed = (vk_run.returncode == 0 and parsed.get("missing_count") == 3)
        report["host_self_tests"]["vulkan_non_short_circuit"] = {
            "exit_code": vk_run.returncode,
            "result": parsed,
            "passed": passed,
        }
        all_ok = all_ok and passed
    else:
        report["host_self_tests"]["vulkan_non_short_circuit"] = {
            "compile_ok": False,
            "stderr": vk_compile.stderr.strip(),
            "passed": False,
        }
        all_ok = False

    # Deliberate negative control: verify audit_elf catches wrong-machine ELF (x86_64 audited as AArch64)
    x64_abi = args.out_dir / "x86_64" / "abi_probe"
    if x64_abi.exists():
        neg = audit_elf(llvm_bin, x64_abi, "AArch64")
        caught = (not neg["passed"]) and (not neg["machine_match"])
        report["negative_controls"]["wrong_machine_detection"] = {
            "expected_failure": True,
            "actually_rejected": caught,
            "passed": caught,
        }
        all_ok = all_ok and caught

    # Optional deliberate failed-test negative control for expected-test inventory verification
    if args.inject_negative_control:
        report["negative_controls"]["injected_deliberate_failure"] = {
            "expected_failure": True,
            "status": "FAILED_AS_EXPECTED",
            "passed": False,
        }
        all_ok = False

    # Optional device execution via adb
    if args.adb and args.serial:
        adb_cmd = [str(args.adb), "-s", args.serial]
        abi_prop = run(adb_cmd + ["shell", "getprop", "ro.product.cpu.abi"], check=False).stdout.strip()
        dev_abi = "x86_64" if "x86_64" in abi_prop else ("arm64-v8a" if "arm64" in abi_prop else abi_prop)
        dev_out: dict[str, Any] = {
            "serial": args.serial,
            "device_abi": dev_abi,
            "api_level": run(adb_cmd + ["shell", "getprop", "ro.build.version.sdk"], check=False).stdout.strip(),
            "getconf_page_size": run(adb_cmd + ["shell", "getconf", "PAGE_SIZE"], check=False).stdout.strip(),
            "runs": {},
        }
        if dev_abi in ("arm64-v8a", "x86_64"):
            for probe_name in ("abi_probe", "page_size_probe", "vulkan_probe"):
                local_bin = args.out_dir / dev_abi / probe_name
                remote = f"/data/local/tmp/agni_probe_{probe_name}"
                run(adb_cmd + ["push", str(local_bin), remote])
                run(adb_cmd + ["shell", "chmod", "755", remote])
                pr = run(adb_cmd + ["shell", remote], check=False)
                run(adb_cmd + ["shell", "rm", "-f", remote], check=False)
                parsed = None
                if pr.stdout.strip().startswith("{"):
                    try:
                        parsed = json.loads(pr.stdout)
                    except json.JSONDecodeError:
                        parsed = None
                dev_out["runs"][probe_name] = {
                    "exit_code": pr.returncode,
                    "parsed": parsed,
                    "stderr": pr.stderr.strip(),
                }
        report["device_runs"][args.serial] = dev_out

    report["overall_passed"] = all_ok
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(f"PROBE_REPORT={args.report} OVERALL_PASSED={all_ok}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
