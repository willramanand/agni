#!/usr/bin/env python3
"""A4-08 real R8 shrinking verification against bindgen-generated ProGuard keep rules."""

from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BINDGEN_CLI = ROOT / "tools" / "android" / "bindgen" / "agni_bindgen.py"
TESTS_DIR = ROOT / "tests" / "android"

JDK_DIR = Path(r"C:\Program Files\Microsoft\jdk-25.0.1.8-hotspot")
JAVAC = JDK_DIR / "bin" / "javac.exe"
JAR = JDK_DIR / "bin" / "jar.exe"
JAVA = JDK_DIR / "bin" / "java.exe"

ANDROID_SDK = Path(r"C:\Users\willr\AppData\Local\Android\Sdk")
ANDROID_JAR = ANDROID_SDK / "platforms" / "android-35" / "android.jar"
R8_JAR = ANDROID_SDK / "build-tools" / "35.0.0" / "lib" / "d8.jar"
DEXDUMP = ANDROID_SDK / "build-tools" / "35.0.0" / "dexdump.exe"


def run_step(name: str, cmd: list[str]) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        print(f"FAIL [{name}] rc={proc.returncode}\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}", file=sys.stderr)
        raise SystemExit(1)
    return proc


def main() -> int:
    if not (ANDROID_JAR.exists() and R8_JAR.exists() and DEXDUMP.exists()):
        print("FAIL: Android SDK android.jar / d8.jar / dexdump.exe missing", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="agni_a4_r8_") as td:
        work = Path(td)
        gen = work / "gen"
        cls = work / "cls"
        dex = work / "dex"
        gen.mkdir()
        cls.mkdir()
        dex.mkdir()

        desc_path = TESTS_DIR / "a4_jvm_bindings.json"
        hdr_path = TESTS_DIR / "a4_jvm_exports.h"
        run_step("bindgen", [
            sys.executable, str(BINDGEN_CLI),
            "--descriptor", str(desc_path),
            "--header", str(hdr_path),
            "--kotlin-out", str(gen / "kt"),
            "--c-out", str(gen / "c"),
            "--version-script-out", str(gen / "agni_a4_test.map"),
            "--keep-rules-out", str(gen / "agni_a4_test.pro"),
            "--manifest-out", str(gen / "binding-manifest.json"),
        ])
        manifest = json.loads((gen / "binding-manifest.json").read_text(encoding="utf-8"))
        keep_pro = gen / "agni_a4_test.pro"

        # Compile AgniA4Native with Java 17 target so Android R8 handles classfile version cleanly.
        run_step("javac", [
            str(JAVAC), "--release", "17", "-d", str(cls),
            str(TESTS_DIR / "a4_jvm_harness" / "dev" / "agni" / "a4" / "AgniA4Native.java"),
        ])
        in_jar = work / "input.jar"
        run_step("jar", [str(JAR), "cf", str(in_jar), "-C", str(cls), "."])

        # Run REAL R8 shrinking + obfuscation + optimization with ONLY bindgen keep rules!
        run_step("r8", [
            str(JAVA), "-cp", str(R8_JAR), "com.android.tools.r8.R8",
            "--release",
            "--min-api", "28",
            "--lib", str(ANDROID_JAR),
            "--pg-conf", str(keep_pro),
            "--pg-map-output", str(work / "mapping.txt"),
            "--output", str(dex),
            str(in_jar),
        ])

        dex_file = dex / "classes.dex"
        if not dex_file.exists():
            print("FAIL: R8 did not produce classes.dex", file=sys.stderr)
            return 1

        dump = run_step("dexdump", [str(DEXDUMP), "-d", str(dex_file)]).stdout
        # Verify class binary name survived obfuscation intact
        class_desc = f"L{manifest['class_binary_name']};"
        if class_desc not in dump:
            print(f"FAIL: R8 stripped/renamed class {class_desc}\n{dump}", file=sys.stderr)
            return 1
        # Verify EVERY native method survived with exact name, JVM descriptor, and STATIC flag
        for m in manifest["methods"]:
            pat = (
                rf"name\s*:\s*'{re.escape(m['name'])}'\s+"
                rf"type\s*:\s*'{re.escape(m['descriptor'])}'\s+"
                rf"access\s*:\s*0x[0-9a-fA-F]+\s*\(([^)]+)\)"
            )
            match = re.search(pat, dump)
            if not match:
                print(
                    f"FAIL: R8 stripped/renamed native method {m['name']}{m['descriptor']}\n{dump}",
                    file=sys.stderr,
                )
                return 1
            flags = match.group(1)
            if "NATIVE" not in flags:
                print(f"FAIL: {m['name']} missing NATIVE flag: {flags}", file=sys.stderr)
                return 1
            has_static = "STATIC" in flags
            if has_static != bool(m["is_static"]):
                print(
                    f"FAIL: R8 static mismatch for {m['name']} (expected is_static={m['is_static']}, got flags={flags})",
                    file=sys.stderr,
                )
                return 1

        # Negative control: run R8 WITHOUT keep rules and verify it strips AgniA4Native
        empty_pro = work / "empty.pro"
        empty_pro.write_text("# intentionally empty\n", encoding="utf-8")
        dex_neg = work / "dex_neg"
        dex_neg.mkdir()
        run_step("r8-neg", [
            str(JAVA), "-cp", str(R8_JAR), "com.android.tools.r8.R8",
            "--release",
            "--min-api", "28",
            "--lib", str(ANDROID_JAR),
            "--pg-conf", str(empty_pro),
            "--output", str(dex_neg),
            str(in_jar),
        ])
        if (dex_neg / "classes.dex").exists():
            neg_dump = run_step("dexdump-neg", [str(DEXDUMP), "-d", str(dex_neg / "classes.dex")]).stdout
            if class_desc in neg_dump:
                print("FAIL: R8 negative control did NOT strip AgniA4Native without keep rules", file=sys.stderr)
                return 1

    print("A4_R8_SHRINK_VERIFY: PASS (all 8 native methods + class preserved; negative control stripped)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
