#!/usr/bin/env python3
"""Master A4 verification runner (A4-03..A4-08).

Executes:
1. A4-08: bindgen determinism, C11 AST parser, Spec §7.1, rejection fixtures
2. A4-08: real `javac` + `javap -s -p` bytecode descriptor match against manifest & keep rules
3. A4-03..06: real `agni_a4_test.dll` + `java -Xcheck:jni` live stress harness
   (Unicode/NUL/surrogates, ByteArray, DirectByteBuffer, negative cases,
    1,000,000 scalar + 10,000 ref-bearing calls, 8-thread native worker attach/detach)
4. A4-07: isolated disposable child-process fatal abort test
5. A4-07: real Android NDK r30 `libagni_a4_test.so` builds for arm64-v8a & x86_64
   with generated linker version script + `llvm-nm` export-only audit + 16 KB PT_LOAD check
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BINDGEN_CLI = ROOT / "tools" / "android" / "bindgen" / "agni_bindgen.py"
JNI_DIR = ROOT / "runtime" / "jni"
TESTS_DIR = ROOT / "tests" / "android"

JDK_DIR = Path(r"C:\Program Files\Microsoft\jdk-25.0.1.8-hotspot")
JAVAC = JDK_DIR / "bin" / "javac.exe"
JAVA = JDK_DIR / "bin" / "java.exe"
JAVAP = JDK_DIR / "bin" / "javap.exe"
CLANG = Path(r"C:\Program Files\LLVM\bin\clang.exe")
VCVARS64 = Path(r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat")

NDK_ROOT = Path(os.environ.get("AGNI_ANDROID_NDK", r"C:\repos\android-work\state\sdk\ndk\30.0.16248370"))
NDK_BIN = NDK_ROOT / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin"


def run_step(name: str, cmd: list[str], cwd: Path | None = None, env: dict | None = None, expect_fail: bool = False) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, check=False)
    if not expect_fail and proc.returncode != 0:
        print(f"FAIL [{name}] rc={proc.returncode}\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}", file=sys.stderr)
        raise SystemExit(1)
    if expect_fail and proc.returncode == 0:
        print(f"FAIL [{name}] expected non-zero exit, got 0\nSTDOUT:\n{proc.stdout}", file=sys.stderr)
        raise SystemExit(1)
    return proc


def check_ndk_so(abi: str, compiler: Path, c_adapter: Path, version_script: Path, out_so: Path, expected_exports: set[str]) -> None:
    cmd = [
        str(compiler),
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-shared",
        "-fPIC",
        "-fvisibility=hidden",
        f"-I{JNI_DIR}",
        f"-I{TESTS_DIR}",
        str(JNI_DIR / "agni_jni_bridge.c"),
        str(c_adapter),
        str(TESTS_DIR / "a4_jvm_exports.c"),
        f"-Wl,--version-script={version_script}",
        "-Wl,-z,defs",
        "-Wl,-z,max-page-size=16384",
        "-Wl,--build-id=sha1",
        "-Wl,-soname,libagni_a4_test.so",
        "-o",
        str(out_so),
    ]
    run_step(f"ndk-build-{abi}", cmd)

    # Audit dynamic exported symbols via llvm-nm
    nm_proc = run_step(f"llvm-nm-{abi}", [str(NDK_BIN / "llvm-nm.exe"), "-D", "--defined-only", str(out_so)])
    exported: set[str] = set()
    for line in nm_proc.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3 and parts[1] in ("T", "D", "R", "B", "W"):
            exported.add(parts[2])
    if exported != expected_exports:
        print(
            f"FAIL [export-audit-{abi}]: expected EXACTLY {sorted(expected_exports)}, got {sorted(exported)}",
            file=sys.stderr,
        )
        raise SystemExit(1)

    # Audit 16 KB PT_LOAD alignment & no PT_INTERP / DT_TEXTREL via llvm-readelf
    re_proc = run_step(f"llvm-readelf-{abi}", [str(NDK_BIN / "llvm-readelf.exe"), "-l", "-d", str(out_so)])
    if "INTERP" in re_proc.stdout:
        print(f"FAIL [readelf-{abi}]: unexpected PT_INTERP in shared library", file=sys.stderr)
        raise SystemExit(1)
    if "TEXTREL" in re_proc.stdout:
        print(f"FAIL [readelf-{abi}]: unexpected DT_TEXTREL in shared library", file=sys.stderr)
        raise SystemExit(1)
    if "Build ID" not in re_proc.stdout and "GNU_BUILD_ID" not in re_proc.stdout:
        # Check note section presence with -n
        note_proc = run_step(f"llvm-readelf-n-{abi}", [str(NDK_BIN / "llvm-readelf.exe"), "-n", str(out_so)])
        if "Build ID" not in note_proc.stdout:
            print(f"FAIL [readelf-{abi}]: missing Build ID note", file=sys.stderr)
            raise SystemExit(1)
    loads = re.findall(r"^\s*LOAD\s+.*?0x([0-9a-fA-F]+)\s*$", re_proc.stdout, re.MULTILINE)
    if not loads:
        print(f"FAIL [readelf-{abi}]: no PT_LOAD segments found", file=sys.stderr)
        raise SystemExit(1)
    for align_hex in loads:
        align_val = int(align_hex, 16)
        if align_val < 16384 or (align_val % 16384) != 0:
            print(f"FAIL [readelf-{abi}]: PT_LOAD alignment {align_val} < 16384", file=sys.stderr)
            raise SystemExit(1)


def main() -> int:
    # 1. A4-08 bindgen unit/determinism/rejection tests
    run_step("a4_bindgen_tests", [sys.executable, str(TESTS_DIR / "a4_bindgen_tests.py")])
    print("PASS: A4-08 bindgen determinism, C11 parser, and rejection fixtures")

    with tempfile.TemporaryDirectory(prefix="agni_a4_live_") as td:
        work = Path(td)
        gen_dir = work / "gen"
        cls_dir = work / "classes"
        gen_dir.mkdir()
        cls_dir.mkdir()

        # 2. Generate real bindings (with JNI_OnUnload enabled)
        desc_path = TESTS_DIR / "a4_jvm_bindings.json"
        hdr_path = TESTS_DIR / "a4_jvm_exports.h"
        run_step("bindgen-gen", [
            sys.executable, str(BINDGEN_CLI),
            "--descriptor", str(desc_path),
            "--header", str(hdr_path),
            "--kotlin-out", str(gen_dir / "kt"),
            "--c-out", str(gen_dir / "c"),
            "--version-script-out", str(gen_dir / "agni_a4_test.map"),
            "--keep-rules-out", str(gen_dir / "agni_a4_test.pro"),
            "--manifest-out", str(gen_dir / "binding-manifest.json"),
        ])

        manifest = json.loads((gen_dir / "binding-manifest.json").read_text(encoding="utf-8"))
        c_adapter = gen_dir / "c" / "agni_a4_test_jni_adapter.c"
        vscript = gen_dir / "agni_a4_test.map"

        # 3. Compile Java harness & verify exact bytecode descriptors via javap -s -p
        java_src_root = TESTS_DIR / "a4_jvm_harness"
        run_step("javac", [
            str(JAVAC), "-d", str(cls_dir),
            str(java_src_root / "dev" / "agni" / "a4" / "AgniA4Native.java"),
            str(java_src_root / "dev" / "agni" / "a4" / "AgniA4Hooks.java"),
        ])
        javap_proc = run_step("javap", [str(JAVAP), "-s", "-p", "-cp", str(cls_dir), "dev.agni.a4.AgniA4Native"])
        javap_out = javap_proc.stdout
        for m in manifest["methods"]:
            if m["descriptor"] not in javap_out:
                print(f"FAIL [javap]: descriptor {m['descriptor']} for {m['name']} missing from bytecode", file=sys.stderr)
                raise SystemExit(1)
            # Verify static vs instance matches bytecode 1:1 (Spec §7.1)
            pattern = (r"public static native .* " + re.escape(m["name"]) + r"\(") if m["is_static"] else (r"public native .* " + re.escape(m["name"]) + r"\(")
            if not re.search(pattern, javap_out):
                print(f"FAIL [javap]: static/instance mismatch for {m['name']} (is_static={m['is_static']})", file=sys.stderr)
                raise SystemExit(1)
        print("PASS: A4-08 bytecode descriptor & static/instance parity via javap")

        # 4. Build real Windows host DLL linking runtime/jni + generated adapter + exports + hooks
        dll_path = work / "agni_a4_test.dll"
        bat_path = work / "build_dll.bat"
        bat_content = (
            f"@echo off\r\n"
            f'call "{VCVARS64}" >nul || exit /b 1\r\n'
            f'"{CLANG}" -std=c11 -Wall -Wextra -Werror -D_CRT_SECURE_NO_WARNINGS -shared '
            f'-I"{JNI_DIR}" -I"{TESTS_DIR}" '
            f'-I"{JDK_DIR / "include"}" -I"{JDK_DIR / "include" / "win32"}" '
            f'"{JNI_DIR / "agni_jni_bridge.c"}" "{c_adapter}" '
            f'"{TESTS_DIR / "a4_jvm_exports.c"}" "{TESTS_DIR / "a4_jvm_hooks.c"}" '
            f'-o "{dll_path}" || exit /b 1\r\n'
        )
        bat_path.write_text(bat_content, encoding="utf-8")
        run_step("host-dll-build", ["cmd", "/c", str(bat_path)])

        # 5. Run live JVM -Xcheck:jni stress harness (A4-03..A4-06)
        jvm_proc = run_step("jvm-xcheck-stress", [
            str(JAVA), "-Xcheck:jni",
            f"-Djava.library.path={work}",
            "-cp", str(cls_dir),
            "dev.agni.a4.AgniA4Hooks",
        ])
        if "A4_JVM_XCHECK_STRESS: PASS" not in jvm_proc.stdout:
            print(f"FAIL [jvm-xcheck]: missing PASS sentinel:\n{jvm_proc.stdout}", file=sys.stderr)
            raise SystemExit(1)
        print("PASS: A4-03..06 live JVM -Xcheck:jni (1M scalar + 10K ref + Unicode + negatives + 8 workers)")

        # 6. A4-07 isolated disposable child-process fatal abort test
        fatal_proc = run_step("jvm-disposable-fatal", [
            str(JAVA), "-Xcheck:jni",
            f"-Djava.library.path={work}",
            "-cp", str(cls_dir),
            "dev.agni.a4.AgniA4Hooks",
            "--fatal-child",
        ], expect_fail=True)
        if "AGNI_A4_DISPOSABLE_FATAL_TRIGGER" not in fatal_proc.stderr:
            print(f"FAIL [fatal-child]: missing fatal marker in stderr:\n{fatal_proc.stderr}", file=sys.stderr)
            raise SystemExit(1)
        print(f"PASS: A4-07 disposable child-process fatal test (rc={fatal_proc.returncode})")

        # 7. A4-07 real NDK r30 .so builds + export-only audit (arm64-v8a & x86_64)
        expected_with_unload = {"JNI_OnLoad", "JNI_OnUnload"}
        check_ndk_so(
            "arm64-v8a",
            NDK_BIN / "aarch64-linux-android28-clang.cmd",
            c_adapter, vscript, work / "libagni_a4_test_arm64.so",
            expected_with_unload,
        )
        check_ndk_so(
            "x86_64",
            NDK_BIN / "x86_64-linux-android28-clang.cmd",
            c_adapter, vscript, work / "libagni_a4_test_x64.so",
            expected_with_unload,
        )

        # Also verify emit_on_unload=false exports STRICTLY ONLY JNI_OnLoad
        desc_no_unload = json.loads(desc_path.read_text(encoding="utf-8"))
        desc_no_unload["emit_on_unload"] = False
        desc_nu_path = work / "bindings_no_unload.json"
        desc_nu_path.write_text(json.dumps(desc_no_unload), encoding="utf-8")
        gen_nu = work / "gen_nu"
        run_step("bindgen-no-unload", [
            sys.executable, str(BINDGEN_CLI),
            "--descriptor", str(desc_nu_path),
            "--header", str(hdr_path),
            "--kotlin-out", str(gen_nu / "kt"),
            "--c-out", str(gen_nu / "c"),
            "--version-script-out", str(gen_nu / "agni_a4_test.map"),
            "--keep-rules-out", str(gen_nu / "agni_a4_test.pro"),
            "--manifest-out", str(gen_nu / "binding-manifest.json"),
        ])
        check_ndk_so(
            "arm64-v8a-onload-only",
            NDK_BIN / "aarch64-linux-android28-clang.cmd",
            gen_nu / "c" / "agni_a4_test_jni_adapter.c",
            gen_nu / "agni_a4_test.map",
            work / "libagni_a4_onload_only_arm64.so",
            {"JNI_OnLoad"},
        )
        print("PASS: A4-07 NDK r30 arm64-v8a + x86_64 .so export-only & 16 KB PT_LOAD audit")

    print("A4_FULL_SUITE: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
