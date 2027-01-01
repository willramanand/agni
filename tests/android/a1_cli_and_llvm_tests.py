#!/usr/bin/env python3
"""End-to-end A1 CLI, LLVM ABI (+reserve-x18), doctor, and predicate tests against real agni.exe."""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def run_cmd(args: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(args, env=env, capture_output=True, text=True, check=False)


def clean_android_env() -> dict[str, str]:
    env = dict(os.environ)
    env["AGNI_DAEMON"] = "0"
    env.pop("AGNI_ANDROID_NDK", None)
    env.pop("AGNI_TARGET_SDK", None)
    env.pop("ANDROID_SDK_ROOT", None)
    env.pop("ANDROID_HOME", None)
    return env


def read_elf_machine(path: Path) -> int:
    data = path.read_bytes()
    assert data[:4] == b"\x7fELF", f"not ELF: {path}"
    assert data[4] == 2 and data[5] == 1, f"expected ELF64 LE: {path}"
    return struct.unpack_from("<H", data, 18)[0]


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: a1_cli_and_llvm_tests.py <agni.exe> [ndk_root]", file=sys.stderr)
        return 2
    agni = str(Path(sys.argv[1]).resolve())
    ndk_root = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("AGNI_ANDROID_NDK", "")
    failures: list[str] = []

    def expect(cond: bool, msg: str) -> None:
        if not cond:
            failures.append(msg)
            print(f"FAIL: {msg}", file=sys.stderr)

    no_ndk_env = clean_android_env()

    # 1. Capabilities JSON lists 8 profiles including android-arm64 & android-x64.
    cap = run_cmd([agni, "capabilities", "--format", "json"], env=no_ndk_env)
    expect(cap.returncode == 0, f"capabilities rc={cap.returncode}: {cap.stderr}")
    if cap.returncode == 0:
        data = json.loads(cap.stdout)
        targets = {t["name"]: t for t in data.get("targets", [])}
        expect("android-arm64" in targets, "android-arm64 present in capabilities")
        expect("android-x64" in targets, "android-x64 present in capabilities")
        expect(len(targets) == 8, f"expected 8 targets in capabilities, got {len(targets)}")

    with tempfile.TemporaryDirectory(prefix="agni-a1-cli-") as tmp_str:
        tmp = Path(tmp_str)
        src = tmp / "sample.agni"
        src.write_text(
            'module sample;\n\n'
            '@target::os("android") pub fn os_tag(): i32 { return 10; }\n'
            '@target::os("linux") pub fn os_tag(): i32 { return 20; }\n'
            '@target::os("windows") pub fn os_tag(): i32 { return 30; }\n'
            '@target::env("bionic") pub fn env_tag(): i32 { return 1; }\n'
            '@target::not(env("bionic")) pub fn env_tag(): i32 { return 2; }\n'
            '@target::family("posix") pub fn is_posix(): bool { return true; }\n'
            '@target::not(family("posix")) pub fn is_posix(): bool { return false; }\n'
            'pub fn add_and_call(a: i64, b: i64, c: i64, d: i64, e: i64, f: i64, g: i64, h: i64): i64 {\n'
            '    return a + b + c + d + e + f + g + h + (os_tag() as i64) + (env_tag() as i64);\n'
            '}\n'
            'fn main(): i32 {\n'
            '    return if (is_posix()) { os_tag() + env_tag() } else { 0 };\n'
            '}\n',
            encoding="utf-8",
        )

        # 2. Pure check succeeds WITHOUT NDK for both Android targets & desktop Linux.
        for tgt in ("android-arm64", "android-x64", "linux-x64", "linux-arm64"):
            res = run_cmd([agni, "check", "--target", tgt, str(src)], env=no_ndk_env)
            expect(res.returncode == 0, f"check {tgt} failed without NDK: {res.stderr}")

        # 3. Pure --emit-obj succeeds WITHOUT NDK and produces valid ELF64 objects with right e_machine.
        for tgt, expected_machine in (("android-arm64", 183), ("android-x64", 62)):
            out_dir = tmp / f"obj-{tgt}"
            res = run_cmd([agni, "build", "--emit-obj", "--target", tgt, "-o", str(out_dir), str(src)], env=no_ndk_env)
            expect(res.returncode == 0, f"emit-obj {tgt} failed without NDK: {res.stderr}")
            objs = list(out_dir.glob("*.o"))
            expect(len(objs) > 0, f"no .o emitted for {tgt}")
            if objs:
                machine = read_elf_machine(objs[0])
                expect(machine == expected_machine, f"{tgt} e_machine={machine} expected={expected_machine}")

        # 4. --emit-asm / llvm-objdump for android-arm64 verifies +reserve-x18 (x18/w18 never used).
        obj_dir = tmp / "obj-arm64-asm"
        asm_res = run_cmd(
            [agni, "build", "--target", "android-arm64", "--emit-obj", "-o", str(obj_dir), str(src)],
            env=no_ndk_env,
        )
        expect(asm_res.returncode == 0, f"arm64 asm emit-obj failed: {asm_res.stderr}")
        if ndk_root and Path(ndk_root).is_dir():
            objdump = Path(ndk_root) / "toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-objdump.exe"
            arm_objs = list(obj_dir.glob("*.o"))
            if objdump.is_file() and arm_objs:
                dis = run_cmd([str(objdump), "-d", str(arm_objs[0])], env=no_ndk_env)
                expect(dis.returncode == 0, f"llvm-objdump failed: {dis.stderr}")
                bad = [ln for ln in dis.stdout.splitlines() if " x18" in ln or ",x18" in ln or " w18" in ln or ",w18" in ln]
                expect(not bad, f"android-arm64 emitted x18/w18 usage: {bad[:5]}")

        # 5. Negative CLI controls without NDK / unsupported operations.
        neg_cases = [
            (["build", "--target", "android-arm64", "--cpu=native", "--emit-obj", "-o", str(tmp / "n1"), str(src)], "cpu_native_cross"),
            (["build", "--target", "android-arm64", "--lto=full", "--release", "--lib", "shared", str(src)], "android_operation_unsupported"),
            (["build", "--target", "android-arm64", "--sanitize=address", str(src)], "android_operation_unsupported"),
            (["run", "--target", "android-arm64", "--runner=qemu-user", str(src)], "android_runner_required"),
            (["build", "--target", "android-arm64", "--android-api", "28", "--android-api", "30", "--emit-obj", "-o", str(tmp / "n2"), str(src)], "android_api_conflict"),
            (["build", "--target", "android-arm64", "--lib", "shared", "--android-api", "28", "-o", str(tmp / "libn.so"), str(src)], "android_ndk_missing"),
            (["build", "--target", "android-arm64", "-o", str(tmp / "exe"), str(src)], "android_operation_unsupported"),
        ]
        for extra, reason in neg_cases:
            r = run_cmd([agni, *extra], env=no_ndk_env)
            combined = r.stdout + r.stderr
            expect(r.returncode != 0, f"expected failure for {extra}, got rc=0")
            expect(reason in combined, f"expected reason '{reason}' in output for {extra}, got: {combined[:300]}")

        # 6. Target doctor without NDK and with real NDK + --verify (shared-only PIC probe).
        doc_miss = run_cmd([agni, "target", "doctor", "--target", "android-arm64", "--format", "json"], env=no_ndk_env)
        expect(doc_miss.returncode != 0, "doctor without NDK should exit nonzero")
        if doc_miss.stdout.strip():
            d = json.loads(doc_miss.stdout)
            expect(d["schema"] == 2, f"doctor schema={d['schema']}")
            expect(d["capability_status"] == "unsupported", f"expected unsupported, got {d['capability_status']}")
            expect(d["link"]["executable"] is False, "android executable link must be false")

        if ndk_root and Path(ndk_root).is_dir():
            for tgt in ("android-arm64", "android-x64"):
                doc_ok = run_cmd(
                    [agni, "target", "doctor", "--target", tgt, "--android-ndk", ndk_root,
                     "--android-api", "28", "--verify", "--format", "json"],
                    env=no_ndk_env,
                )
                expect(doc_ok.returncode == 0, f"doctor --verify {tgt} failed: {doc_ok.stdout} {doc_ok.stderr}")
                if doc_ok.stdout.strip():
                    d = json.loads(doc_ok.stdout)
                    expect(d["capability_status"] == "verified", f"{tgt} status={d['capability_status']}")
                    expect(d["verify"]["passed"] is True, f"{tgt} verify.passed!=true")
                    expect(d["link"]["executable"] is False, f"{tgt} link.executable must stay false")
                    expect(d["link"]["shared"] is True and d["link"]["static"] is True, f"{tgt} shared/static true")

            # Regression test for #73/#76: --android-ndk <path> and --android-ndk=<path> (with
            # AGNI_ANDROID_NDK unset) MUST reach ResolveAndroidProvider on `build` (never fail with
            # android_ndk_missing; should advance to android_runtime_missing when --target-sdk omitted).
            for ndk_args in (
                ["--android-ndk", ndk_root, "--android-api", "28"],
                [f"--android-ndk={ndk_root}", "--android-api=28"],
            ):
                reg = run_cmd(
                    [agni, "build", "--target", "android-arm64", *ndk_args, "--lib", "static",
                     "-o", str(tmp / "reg.a"), str(src)],
                    env=no_ndk_env,
                )
                combined = reg.stdout + reg.stderr
                expect("android_ndk_missing" not in combined, f"{ndk_args} erroneously returned android_ndk_missing: {combined[:300]}")
                expect("android_runtime_missing" in combined, f"{ndk_args} expected android_runtime_missing, got: {combined[:300]}")

            # Also verify real build --lib shared works when runtime pack exists (both --android-ndk forms).
            rt_pack = Path(ndk_root).parents[1] / "out" / "a2-pack-a" / "android-arm64"
            if rt_pack.is_dir():
                for idx, ndk_args in enumerate((
                    ["--android-ndk", ndk_root, "--android-api", "28"],
                    [f"--android-ndk={ndk_root}", "--android-api=28"],
                )):
                    so_out = tmp / f"libreg_{idx}.so"
                    b = run_cmd(
                        [agni, "build", "--target", "android-arm64", *ndk_args,
                         "--target-sdk", str(rt_pack), "--lib", "shared", "-o", str(so_out), str(src)],
                        env=no_ndk_env,
                    )
                    expect(b.returncode == 0, f"build --lib shared with {ndk_args} failed: {b.stdout} {b.stderr}")
                    expect(so_out.is_file(), f"expected {so_out} to exist")

    if failures:
        print(f"A1_CLI_AND_LLVM_TESTS: FAILED ({len(failures)})", file=sys.stderr)
        return 1
    print("A1_CLI_AND_LLVM_TESTS: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
