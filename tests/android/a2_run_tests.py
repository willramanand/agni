"""Phase A2 verification runner (A2-01..A2-08).

Verifies with the real pinned Android NDK r30 toolchain:
  1. Runtime pack integrity & determinism (both android-arm64 and android-x64).
  2. API-floor negative control: rejects pack whose min_api > app_min_api.
  3. C ABI layout & twins compilation (runtime/android_abi_check.c) for both ABIs.
  4. Shared-library link verification (-shared -Wl,-z,defs -Wl,-z,max-page-size=16384
     -Wl,--build-id=sha1) of tests/android/a2_runtime_tests.c against libagni_android_rt.a
     and lazy builtins.a — checking ELF64 machine, no PT_INTERP, no DT_TEXTREL,
     16 KB PT_LOAD alignment, NT_GNU_BUILD_ID, zero GLIBC_ symbols, zero __errno_location,
     and zero unused vendor archive contamination.
  5. Source hygiene checks: runtime/android_*.c has zero hardcoded 4096 page assumptions;
     runtime/os_random.c guards __ANDROID__ before __linux__ and uses errno macro;
     stdlib/std/sys/android.agni & posix.agni use __errno() on Android.

Usage:
  python tests/android/a2_run_tests.py --ndk <ndk_root> --pack-a <dir> [--pack-b <dir>]
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]
PACK_SCRIPT = REPO_ROOT / "tools" / "android" / "runtime-pack" / "build_runtime_pack.py"

TARGETS = (
    ("android-arm64", "aarch64-linux-android28", "AArch64"),
    ("android-x64", "x86_64-linux-android28", "Advanced Micro Devices X86-64"),
)


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )
    return proc


def check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def check_source_hygiene() -> None:
    # 1. os_random.c: __ANDROID__ before __linux__, uses errno macro (never __errno_location in Android branch).
    os_rand = (REPO_ROOT / "runtime" / "os_random.c").read_text(encoding="utf-8")
    idx_android = os_rand.rfind("#elif defined(__ANDROID__)")
    idx_linux = os_rand.rfind("#elif defined(__linux__)")
    check(0 < idx_android < idx_linux, "os_random.c must guard __ANDROID__ before __linux__")
    android_block = os_rand[idx_android:idx_linux]
    check("__errno_location" not in android_block, "os_random.c Android branch must not use __errno_location")
    check("errno" in android_block and "getrandom" in android_block and "/dev/urandom" in android_block,
          "os_random.c Android branch must use getrandom + /dev/urandom + errno macro")

    # 2. Zero hardcoded 4096 page assumptions in non-comment code lines of runtime/android_*.c.
    for path in sorted((REPO_ROOT / "runtime").glob("android_*.c")):
        for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            code_part = line.split("//", 1)[0]
            check("4096" not in code_part, f"hardcoded 4096 found in {path.name}:{lineno}")

    # 3. Every __errno_location in stdlib must be paired with an __errno() Android branch.
    for path in sorted((REPO_ROOT / "stdlib" / "std").rglob("*.agni")):
        text = path.read_text(encoding="utf-8")
        if "__errno_location" in text:
            check('@target::os("android")' in text and "__errno()" in text,
                  f"{path.relative_to(REPO_ROOT)} has __errno_location without Android __errno() branch")

    # 4. Guarded page size constant on Android must be 39, not 30.
    for rel in ("stdlib/std/memory/guarded.agni", "stdlib/std/memory/protected.agni"):
        text = (REPO_ROOT / rel).read_text(encoding="utf-8")
        check(re.search(r'@target::os\("android"\)\s+const SC_PAGESIZE: c_int = 39;', text),
              f"{rel} must set Bionic SC_PAGESIZE = 39 for Android")

    # 5. All 57 top-level stdlib modules listed in stdlib-portability-matrix.md.
    matrix = (REPO_ROOT / "docs" / "android" / "stdlib-portability-matrix.md").read_text(encoding="utf-8")
    for mod_file in sorted((REPO_ROOT / "stdlib" / "std").glob("*.agni")):
        mod_name = f"`std::{mod_file.stem}`"
        check(mod_name in matrix, f"missing module {mod_name} in stdlib-portability-matrix.md")


def verify_dso_elf(readelf: str, nm: str, dso: Path, expected_machine: str) -> None:
    hdr = run([readelf, "-h", "-l", "-d", "-n", str(dso)])
    check(hdr.returncode == 0, f"readelf failed on {dso}: {hdr.stderr}")
    out = hdr.stdout
    check(f"Machine:                           {expected_machine}" in out or expected_machine in out,
          f"ELF machine mismatch in {dso}")
    check("INTERP" not in out and "program interpreter" not in out, f"DSO must not have PT_INTERP: {dso}")
    check("TEXTREL" not in out, f"DSO must not have DT_TEXTREL: {dso}")
    check("GNU_BUILD_ID" in out or "Build ID:" in out, f"DSO missing NT_GNU_BUILD_ID: {dso}")
    # Check every PT_LOAD segment alignment >= 16384 (0x4000).
    for line in out.splitlines():
        if line.strip().startswith("LOAD"):
            parts = line.split()
            align_tok = parts[-1]
            align_val = int(align_tok, 16) if align_tok.startswith("0x") else int(align_tok)
            check(align_val >= 16384, f"PT_LOAD alignment {align_tok} < 0x4000 in {dso}")
    # Check zero GLIBC_ or __errno_location symbols.
    syms = run([nm, "-u", str(dso)])
    check(syms.returncode == 0, f"nm failed on {dso}: {syms.stderr}")
    check("__errno_location" not in syms.stdout, f"forbidden __errno_location in {dso}")
    check("GLIBC_" not in syms.stdout, f"forbidden GLIBC_ symbol in {dso}")
    # Ensure no unused vendor library symbols leaked into minimal runtime test DSO.
    for forbidden_vendor in ("sqlite3_", "SSL_", "nghttp2_", "ngtcp2_", "ZSTD_", "LZ4_", "argon2_"):
        check(forbidden_vendor not in syms.stdout, f"vendor symbol {forbidden_vendor} leaked into {dso}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--pack-a", type=Path, required=True)
    parser.add_argument("--pack-b", type=Path, default=None)
    args = parser.parse_args()

    check_source_hygiene()

    exe = ".exe" if os.name == "nt" else ""
    bin_dir = args.ndk / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin"
    clang = str(bin_dir / f"clang{exe}")
    nm = str(bin_dir / f"llvm-nm{exe}")
    readelf = str(bin_dir / f"llvm-readelf{exe}")

    results: dict[str, object] = {"source_hygiene": "PASS", "targets": {}}

    with tempfile.TemporaryDirectory(prefix="agni-a2-verify-") as td:
        tmp = Path(td)
        for target, triple, machine_name in TARGETS:
            pack_a = args.pack_a / target
            # 1. Verify runtime pack with NDK.
            vp = run([sys.executable, str(PACK_SCRIPT), "verify", str(pack_a),
                      "--ndk", str(args.ndk), "--app-min-api", "28"])
            check(vp.returncode == 0, f"pack verify failed for {target}: {vp.stderr}")

            # 2. Negative control: reject pack whose min_api (28) > app_min_api (24).
            neg = run([sys.executable, str(PACK_SCRIPT), "verify", str(pack_a),
                       "--app-min-api", "24"])
            check(neg.returncode != 0 and "android_runtime_api_floor" in neg.stderr,
                  f"API-floor negative control did not fail as expected for {target}: {neg.stderr}")

            # 3. Optional determinism compare against pack-b.
            det_ok = None
            if args.pack_b is not None:
                cmp_p = run([sys.executable, str(PACK_SCRIPT), "compare",
                             str(pack_a), str(args.pack_b / target)])
                check(cmp_p.returncode == 0, f"determinism compare failed for {target}: {cmp_p.stdout}")
                det_ok = True

            # 4. Compile C ABI twins fixture.
            abi_obj = tmp / f"{target}-abi.o"
            abi_c = run([clang, f"--target={triple}", "-std=c11", "-O2", "-fPIC",
                         "-Wall", "-Wextra", "-Werror",
                         "-c", str(REPO_ROOT / "runtime" / "android_abi_check.c"),
                         "-o", str(abi_obj)])
            check(abi_c.returncode == 0, f"android_abi_check.c failed for {target}: {abi_c.stderr}")
            abi_syms = run([nm, "-g", str(abi_obj)])
            for fn in ("agni_abi_twin_narrow", "agni_abi_twin_hfa", "agni_abi_twin_large_ret",
                       "agni_abi_twin_varargs", "agni_abi_dump_json"):
                check(fn in abi_syms.stdout, f"missing twin symbol {fn} in {abi_obj}")

            # 5. Link real PIC shared library with runtime tests + android shims + lazy builtins.a + liblog.
            test_obj = tmp / f"{target}-a2-test.o"
            dso_out = tmp / f"libagni_a2_test_{target}.so"
            tc = run([clang, f"--target={triple}", "-std=c11", "-O2", "-fPIC", "-DNDEBUG",
                      "-Wall", "-Wextra", "-Werror",
                      "-c", str(REPO_ROOT / "tests" / "android" / "a2_runtime_tests.c"),
                      "-o", str(test_obj)])
            check(tc.returncode == 0, f"a2_runtime_tests.c compile failed for {target}: {tc.stderr}")
            link = run([clang, f"--target={triple}", "-shared",
                        "-Wl,-z,defs", "-Wl,-z,max-page-size=16384",
                        "-Wl,--build-id=sha1", f"-Wl,-soname,{dso_out.name}",
                        str(test_obj), str(abi_obj),
                        str(pack_a / "runtime" / "libagni_android_rt.a"),
                        str(pack_a / "runtime" / "builtins.a"),
                        "-llog", "-ldl", "-lm", "-lc",
                        "-o", str(dso_out)])
            check(link.returncode == 0, f"DSO link failed for {target}: {link.stderr}")
            verify_dso_elf(readelf, nm, dso_out, machine_name)

            # 6. Also verify panic-O2.o links cleanly into a DSO with -Wl,-z,defs.
            panic_dso = tmp / f"libagni_panic_test_{target}.so"
            plink = run([clang, f"--target={triple}", "-shared",
                         "-Wl,-z,defs", "-Wl,-z,max-page-size=16384",
                         "-Wl,--build-id=sha1", f"-Wl,-soname,{panic_dso.name}",
                         str(pack_a / "runtime" / "panic-O2.o"),
                         str(pack_a / "runtime" / "libagni_android_rt.a"),
                         str(pack_a / "runtime" / "builtins.a"),
                         "-llog", "-ldl", "-lm", "-lc",
                         "-o", str(panic_dso)])
            check(plink.returncode == 0, f"panic DSO link failed for {target}: {plink.stderr}")
            verify_dso_elf(readelf, nm, panic_dso, machine_name)

            results["targets"][target] = {
                "pack_verify": "PASS",
                "api_floor_negative": "PASS",
                "determinism_compare": det_ok,
                "abi_twins_compile": "PASS",
                "runtime_dso_link_16kb": "PASS",
                "panic_dso_link_16kb": "PASS",
                "device_runtime_exec": "NOT_RUN_NO_DEVICE",
            }

    print(json.dumps({"ok": True, "results": results}, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
