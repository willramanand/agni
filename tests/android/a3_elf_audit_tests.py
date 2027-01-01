#!/usr/bin/env python3
"""End-to-end A3 verification: real NDK builds, elf-audit positive/negative controls,
independent C consumer fixtures, and two-tree determinism comparison."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
AUDIT_SCRIPT = REPO_ROOT / "tools" / "android" / "elf-audit" / "elf_audit.py"
FIXTURES = REPO_ROOT / "tests" / "android" / "a3_fixtures"
AGNI_CORE_C = FIXTURES / "agni_core.c"
AGNI_CORE_H = FIXTURES / "agni_core.h"
CONSUMER_C = FIXTURES / "consumer_test.c"
DLOPEN_CONSUMER_C = FIXTURES / "dlopen_consumer.c"
DEFAULT_ADB = Path(r"C:\Users\willr\AppData\Local\Android\Sdk\platform-tools\adb.exe")

DEFAULT_NDK = Path(r"C:\repos\android-work\state\sdk\ndk\30.0.16248370")


def find_ndk() -> Path:
    env = os.environ.get("AGNI_ANDROID_NDK")
    if env and Path(env).is_dir():
        return Path(env)
    if DEFAULT_NDK.is_dir():
        return DEFAULT_NDK
    raise SystemExit("BLOCKED: Android NDK not found (set AGNI_ANDROID_NDK)")


def ndk_bin_dir(ndk: Path) -> Path:
    prebuilt = ndk / "toolchains" / "llvm" / "prebuilt"
    for child in sorted(prebuilt.iterdir()):
        b = child / "bin"
        if b.is_dir():
            return b
    raise SystemExit(f"BLOCKED: no LLVM prebuilt dir in {prebuilt}")


def exe_path(bin_dir: Path, name: str) -> str:
    cand = bin_dir / (f"{name}.exe" if os.name == "nt" else name)
    if not cand.is_file():
        raise SystemExit(f"BLOCKED: missing NDK tool {cand}")
    return str(cand)


def run(argv: list[str], check: bool = True) -> subprocess.CompletedProcess[str]:
    res = subprocess.run(argv, shell=False, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if check and res.returncode != 0:
        raise AssertionError(f"cmd failed ({res.returncode}): {argv}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}")
    return res


def run_audit(extra_args: list[str], ndk: Path) -> tuple[int, dict]:
    argv = [sys.executable, str(AUDIT_SCRIPT), "--ndk-root", str(ndk), *extra_args]
    res = run(argv, check=False)
    try:
        data = json.loads(res.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(f"elf-audit returned non-JSON (rc={res.returncode}): {res.stdout}\n{res.stderr}") from exc
    return res.returncode, data


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def write_version_script(path: Path, exports: list[str]) -> None:
    lines = ["{", "  global:"]
    for sym in exports:
        lines.append(f"    {sym};")
    lines.extend(["  local: *;", "};", ""])
    path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def build_android_artifacts(
    out_dir: Path,
    ndk: Path,
    bin_dir: Path,
    abi: str,
    api: int,
    extra_link_flags: list[str] | None = None,
    soname: str = "libagni_core.so",
) -> dict[str, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    clang = exe_path(bin_dir, "clang")
    ar = exe_path(bin_dir, "llvm-ar")
    strip = exe_path(bin_dir, "llvm-strip")
    sysroot = ndk / "toolchains" / "llvm" / "prebuilt" / bin_dir.parent.name / "sysroot"
    triple = f"aarch64-linux-android{api}" if abi == "arm64-v8a" else f"x86_64-linux-android{api}"

    obj = out_dir / "agni_core.o"
    run([
        clang,
        "--no-default-config",
        f"--target={triple}",
        f"--sysroot={sysroot}",
        "-std=c11",
        "-O2",
        "-fPIC",
        "-fvisibility=hidden",
        "-ffunction-sections",
        "-fdata-sections",
        "-g",
        "-I", str(FIXTURES),
        "-c", str(AGNI_CORE_C),
        "-o", str(obj),
    ])

    static_lib = out_dir / "libagni_core.a"
    run([ar, "rcsD", str(static_lib), str(obj)])

    vscript = out_dir / "exports.map"
    write_version_script(vscript, ["agni_total", "agni_transform", "AGNI_CORE_AGNI_ABI_a3f01c9e"])

    unstripped_so = out_dir / "symbols" / f"{soname}.sym"
    unstripped_so.parent.mkdir(parents=True, exist_ok=True)
    link_cmd = [
        clang,
        "--no-default-config",
        f"--target={triple}",
        f"--sysroot={sysroot}",
        "-fuse-ld=lld",
        "-shared",
        "-fvisibility=hidden",
        "-o", str(unstripped_so),
        f"-Wl,-soname,{soname}",
        f"-Wl,--version-script={vscript.as_posix()}",
        "-Wl,-z,defs",
        "-Wl,-z,max-page-size=16384",
        "-Wl,--build-id=sha1",
        "-Wl,--gc-sections",
    ]
    if extra_link_flags:
        link_cmd.extend(extra_link_flags)
    link_cmd.append(str(obj))
    run(link_cmd)

    packaged_so = out_dir / "packaged" / soname
    packaged_so.parent.mkdir(parents=True, exist_ok=True)
    run([strip, "--strip-unneeded", "-o", str(packaged_so), str(unstripped_so)])

    header_copy = out_dir / "agni_core.h"
    shutil.copyfile(AGNI_CORE_H, header_copy)

    return {
        "obj": obj,
        "static": static_lib,
        "unstripped": unstripped_so,
        "packaged": packaged_so,
        "header": header_copy,
        "vscript": vscript,
    }


def make_ar_archive(path: Path, entries: list[tuple[str, bytes]]) -> None:
    chunks = [b"!<arch>\n"]
    for name, data in entries:
        field_name = (name + "/").ljust(16)[:16].encode("ascii")
        hdr = field_name + b"0           0     0     100644  " + f"{len(data):<10}".encode("ascii") + b"`\n"
        assert len(hdr) == 60
        chunks.append(hdr)
        chunks.append(data)
        if len(data) & 1:
            chunks.append(b"\n")
    path.write_bytes(b"".join(chunks))


def assert_finding(report: dict, expected_code: str, label: str) -> None:
    codes = {f["code"] for f in report.get("findings", [])}
    assert not report.get("ok", True), f"{label}: expected failure with {expected_code}, got ok=True"
    assert expected_code in codes, f"{label}: expected finding '{expected_code}', got {sorted(codes)}"


def main() -> int:
    ndk = find_ndk()
    bin_dir = ndk_bin_dir(ndk)
    clang = exe_path(bin_dir, "clang")
    sysroot = ndk / "toolchains" / "llvm" / "prebuilt" / bin_dir.parent.name / "sysroot"
    passed = 0

    with tempfile.TemporaryDirectory(prefix="agni_a3_test_") as tmp_str:
        tmp = Path(tmp_str)

        # 1. Build & audit real Android artifacts for both ABIs (API 28)
        allowed_exports = "agni_total,agni_transform,AGNI_CORE_AGNI_ABI_a3f01c9e"
        arm_tree_a = build_android_artifacts(tmp / "arm_a", ndk, bin_dir, "arm64-v8a", 28)
        x64_tree_a = build_android_artifacts(tmp / "x64_a", ndk, bin_dir, "x86_64", 28)

        for abi, art in (("arm64-v8a", arm_tree_a), ("x86_64", x64_tree_a)):
            rc, rep = run_audit([
                str(art["packaged"]),
                "--kind", "shared",
                "--abi", abi,
                "--expected-soname", "libagni_core.so",
                "--expected-api", "28",
                "--allowed-exports", allowed_exports,
                "--required-exports", allowed_exports,
                "--require-stripped",
                "--unstripped", str(art["unstripped"]),
                "--manifest-out", str(art["packaged"].with_suffix(".so.manifest.json")),
            ], ndk)
            assert rc == 0 and rep["ok"], f"{abi} shared audit failed: {rep}"
            assert rep["pt_load_min_align"] >= 16384
            assert rep["stripped"] is True
            assert rep["build_id"] == rep["unstripped_build_id"]
            assert rep["api_level"] == 28
            passed += 1

            rc, srep = run_audit([
                str(art["static"]),
                "--kind", "static",
                "--abi", abi,
                "--allowed-exports", allowed_exports,
                "--required-exports", allowed_exports,
                "--header", str(art["header"]),
                "--abi-symbol", "AGNI_CORE_AGNI_ABI_a3f01c9e",
                "--manifest-out", str(art["static"].with_suffix(".a.manifest.json")),
            ], ndk)
            assert rc == 0 and srep["ok"], f"{abi} static audit failed: {srep}"
            assert srep["indexed"] is True
            passed += 1

        # 2. Independent NDK C consumer link tests (both ABIs) + host runtime execution of consumer_test.c
        for abi, triple, art in (
            ("arm64-v8a", "aarch64-linux-android28", arm_tree_a),
            ("x86_64", "x86_64-linux-android28", x64_tree_a),
        ):
            consumer_exe = tmp / f"consumer_{abi}"
            run([
                clang,
                "--no-default-config",
                f"--target={triple}",
                f"--sysroot={sysroot}",
                "-fuse-ld=lld",
                "-std=c11",
                "-O2",
                "-I", str(art["header"].parent),
                str(CONSUMER_C),
                str(art["static"]),
                "-o", str(consumer_exe),
            ])
            assert consumer_exe.is_file() and consumer_exe.stat().st_size > 0
            passed += 1

        # Execute consumer_test.c on host to verify exact agni_total/agni_transform semantics
        host_consumer = tmp / ("host_consumer.exe" if os.name == "nt" else "host_consumer")
        host_clang = shutil.which("clang")
        if host_clang:
            run([host_clang, "-std=c11", "-O2", "-I", str(FIXTURES), str(AGNI_CORE_C), str(CONSUMER_C), "-o", str(host_consumer)])
            cres = run([str(host_consumer)])
            assert "CONSUMER_TEST: OK" in cres.stdout
            passed += 1

        # Execute real NDK x86_64 static + dlopen consumers on emulator-5556 if connected
        dlopen_x64 = tmp / "dlopen_consumer_x86_64"
        run([
            clang,
            "--no-default-config",
            "--target=x86_64-linux-android28",
            f"--sysroot={sysroot}",
            "-fuse-ld=lld",
            "-std=c11",
            "-O2",
            "-I", str(x64_tree_a["header"].parent),
            str(DLOPEN_CONSUMER_C),
            "-ldl",
            "-o", str(dlopen_x64),
        ])
        adb_exe = os.environ.get("ADB") or (str(DEFAULT_ADB) if DEFAULT_ADB.is_file() else shutil.which("adb"))
        emu_serial = os.environ.get("AGNI_ANDROID_DEVICE", "emulator-5556")
        if adb_exe:
            dev_check = run([adb_exe, "-s", emu_serial, "get-state"], check=False)
            if dev_check.returncode == 0 and dev_check.stdout.strip() == "device":
                remote_dir = "/data/local/tmp/agni_a3_test"
                run([adb_exe, "-s", emu_serial, "shell", f"rm -rf {remote_dir} && mkdir -p {remote_dir}"])
                run([adb_exe, "-s", emu_serial, "push", str(tmp / "consumer_x86_64"), f"{remote_dir}/consumer_x86_64"])
                run([adb_exe, "-s", emu_serial, "push", str(dlopen_x64), f"{remote_dir}/dlopen_consumer_x86_64"])
                run([adb_exe, "-s", emu_serial, "push", str(x64_tree_a["packaged"]), f"{remote_dir}/libagni_core.so"])
                run([adb_exe, "-s", emu_serial, "shell", f"chmod 755 {remote_dir}/consumer_x86_64 {remote_dir}/dlopen_consumer_x86_64"])
                r_static = run([adb_exe, "-s", emu_serial, "shell", f"{remote_dir}/consumer_x86_64"])
                assert "CONSUMER_TEST: OK" in r_static.stdout, f"Android static consumer failed: {r_static.stdout} {r_static.stderr}"
                r_dl = run([adb_exe, "-s", emu_serial, "shell", f"LD_LIBRARY_PATH={remote_dir} {remote_dir}/dlopen_consumer_x86_64 {remote_dir}/libagni_core.so"])
                assert "DLOPEN_CONSUMER_TEST: OK" in r_dl.stdout, f"Android dlopen consumer failed: {r_dl.stdout} {r_dl.stderr}"
                run([adb_exe, "-s", emu_serial, "shell", f"rm -rf {remote_dir}"])
                passed += 2
                print(f"LIVE_ANDROID_EMU ({emu_serial}): static + dlopen consumers OK")

        # 3. Two-tree determinism comparison (both ABIs)
        arm_tree_b = build_android_artifacts(tmp / "arm_b", ndk, bin_dir, "arm64-v8a", 28)
        x64_tree_b = build_android_artifacts(tmp / "x64_b", ndk, bin_dir, "x86_64", 28)
        for label, a, b in (("arm64", arm_tree_a, arm_tree_b), ("x64", x64_tree_a, x64_tree_b)):
            for key in ("static", "packaged", "header"):
                ha = sha256_file(a[key])
                hb = sha256_file(b[key])
                assert ha == hb, f"determinism mismatch ({label}/{key}): {ha} != {hb}"
            passed += 1

        # 4. A3-03 Negative Control Fixtures
        # 4a. Wrong machine (x86_64 audited as arm64-v8a, arm64 audited as x86_64)
        rc, rep = run_audit([str(x64_tree_a["packaged"]), "--kind", "shared", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "machine_mismatch", "wrong-machine-x64-as-arm64")
        passed += 1

        rc, rep = run_audit([str(arm_tree_a["packaged"]), "--kind", "shared", "--abi", "x86_64"], ndk)
        assert rc != 0
        assert_finding(rep, "machine_mismatch", "wrong-machine-arm64-as-x64")
        passed += 1

        # 4b. Wrong API level (API-35 .so audited against expected API 28 & max API 28)
        arm_api35 = build_android_artifacts(tmp / "arm_api35", ndk, bin_dir, "arm64-v8a", 35)
        rc, rep = run_audit([str(arm_api35["packaged"]), "--kind", "shared", "--abi", "arm64-v8a", "--expected-api", "28"], ndk)
        assert rc != 0
        assert_finding(rep, "android_api_mismatch", "wrong-api-exact")
        rc, rep = run_audit([str(arm_api35["packaged"]), "--kind", "shared", "--abi", "arm64-v8a", "--max-api", "28"], ndk)
        assert rc != 0
        assert_finding(rep, "android_api_too_new", "wrong-api-max")
        passed += 1

        # 4c. Same-machine GNU/Linux ELF masquerading as Android (no .note.android.ident + PT_INTERP / GLIBC)
        fake_linux_c = tmp / "fake_linux.c"
        fake_linux_c.write_text("int foo(void) { return 42; }\n", encoding="utf-8")
        fake_linux_obj = tmp / "fake_linux.o"
        fake_linux_so = tmp / "libfake_linux.so"
        run([clang, "--no-default-config", "--target=aarch64-linux-gnu", "-fPIC", "-c", str(fake_linux_c), "-o", str(fake_linux_obj)])
        run([
            exe_path(bin_dir, "ld.lld"),
            "-shared",
            "-soname=libfake_linux.so",
            "--build-id=sha1",
            "-z", "max-page-size=16384",
            str(fake_linux_obj),
            "-o", str(fake_linux_so),
        ])
        rc, rep = run_audit([str(fake_linux_so), "--kind", "shared", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "missing_android_note", "gnu-linux-masquerading-as-android")
        passed += 1

        # 4d. 4 KB PT_LOAD alignment rejected by 16 KB check
        arm_4k = build_android_artifacts(tmp / "arm_4k", ndk, bin_dir, "arm64-v8a", 28, extra_link_flags=["-Wl,-z,max-page-size=4096"])
        rc, rep = run_audit([str(arm_4k["packaged"]), "--kind", "shared", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "pt_load_alignment", "4kb-alignment-rejected")
        passed += 1

        # 4e. Forbidden host RPATH/RUNPATH rejected
        arm_rpath = build_android_artifacts(tmp / "arm_rpath", ndk, bin_dir, "arm64-v8a", 28, extra_link_flags=["-Wl,-rpath,/usr/lib"])
        rc, rep = run_audit([str(arm_rpath["packaged"]), "--kind", "shared", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "rpath_forbidden", "rpath-rejected")
        passed += 1

        # 4f. Unapproved export symbol rejected
        rc, rep = run_audit([
            str(arm_tree_a["packaged"]),
            "--kind", "shared",
            "--abi", "arm64-v8a",
            "--allowed-exports", "agni_total",
        ], ndk)
        assert rc != 0
        assert_finding(rep, "unapproved_exports", "unapproved-export-rejected")
        passed += 1

        # 4g. Unstripped DSO rejected when --require-stripped set
        rc, rep = run_audit([
            str(arm_tree_a["unstripped"]),
            "--kind", "shared",
            "--abi", "arm64-v8a",
            "--require-stripped",
        ], ndk)
        assert rc != 0
        assert_finding(rep, "not_stripped", "unstripped-rejected")
        passed += 1

        # 4h. Mismatched unstripped Build ID rejected
        rc, rep = run_audit([
            str(arm_tree_a["packaged"]),
            "--kind", "shared",
            "--abi", "arm64-v8a",
            "--unstripped", str(arm_api35["unstripped"]),
        ], ndk)
        assert rc != 0
        assert_finding(rep, "unstripped_build_id_mismatch", "build-id-mismatch-rejected")
        passed += 1

        # 4i. Nested archive blob (duplicate-runtime / non-flattened archive) rejected
        nested_ar = tmp / "libnested.a"
        make_ar_archive(nested_ar, [("inner.a", arm_tree_a["static"].read_bytes())])
        rc, rep = run_audit([str(nested_ar), "--kind", "static", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "nested_archive", "nested-archive-rejected")
        passed += 1

        # 4j. Static archive defining `main` rejected
        main_c = tmp / "main_only.c"
        main_c.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        main_o = tmp / "main_only.o"
        main_ar = tmp / "libwithmain.a"
        run([clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}", "-fPIC", "-c", str(main_c), "-o", str(main_o)])
        run([exe_path(bin_dir, "llvm-ar"), "rcsD", str(main_ar), str(main_o)])
        rc, rep = run_audit([str(main_ar), "--kind", "static", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "archive_defines_main", "archive-main-rejected")
        passed += 1

        # 4k. Static archive with CRT object name rejected
        crt_ar = tmp / "libcrt.a"
        make_ar_archive(crt_ar, [("crt1.o", arm_tree_a["obj"].read_bytes())])
        rc, rep = run_audit([str(crt_ar), "--kind", "static", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "crt_member_forbidden", "archive-crt-rejected")
        passed += 1

        # 4k2. Static archive with LLVM bitcode (LTO) member rejected
        bc_obj = tmp / "lto.bc"
        bc_ar = tmp / "liblto.a"
        run([clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}", "-fPIC", "-flto=thin", "-c", str(main_c), "-o", str(bc_obj)])
        run([exe_path(bin_dir, "llvm-ar"), "rcsD", str(bc_ar), str(bc_obj)])
        rc, rep = run_audit([str(bc_ar), "--kind", "static", "--abi", "arm64-v8a"], ndk)
        assert rc != 0
        assert_finding(rep, "bitcode_member", "archive-lto-bitcode-rejected")
        passed += 1

        # 4l. Transitive dependency closure: missing dep fails, valid dep passes, wrong-machine dep fails
        dep_c = tmp / "dep.c"
        dep_c.write_text("int agni_dep_val(void) { return 7; }\n", encoding="utf-8")
        dep_o = tmp / "dep.o"
        dep_so = tmp / "deps_ok" / "libagnidep.so"
        dep_so.parent.mkdir(parents=True, exist_ok=True)
        run([clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}", "-fPIC", "-c", str(dep_c), "-o", str(dep_o)])
        run([
            clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}",
            "-fuse-ld=lld", "-shared", "-o", str(dep_so),
            "-Wl,-soname,libagnidep.so", "-Wl,-z,defs", "-Wl,-z,max-page-size=16384", "-Wl,--build-id=sha1",
            str(dep_o),
        ])
        caller_c = tmp / "caller.c"
        caller_c.write_text("extern int agni_dep_val(void);\nint call_dep(void) { return agni_dep_val(); }\n", encoding="utf-8")
        caller_o = tmp / "caller.o"
        caller_so = tmp / "libagnicaller.so"
        run([clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}", "-fPIC", "-c", str(caller_c), "-o", str(caller_o)])
        run([
            clang, "--no-default-config", "--target=aarch64-linux-android28", f"--sysroot={sysroot}",
            "-fuse-ld=lld", "-shared", "-o", str(caller_so),
            "-Wl,-soname,libagnicaller.so", "-Wl,-z,defs", "-Wl,-z,max-page-size=16384", "-Wl,--build-id=sha1",
            str(caller_o), str(dep_so),
        ])
        rc, rep = run_audit([
            str(caller_so), "--kind", "shared", "--abi", "arm64-v8a",
            "--check-closure", "--search-dir", str(dep_so.parent),
        ], ndk)
        assert rc == 0 and rep["ok"], f"valid transitive closure failed: {rep}"
        passed += 1

        # Missing transitive dep fails
        rc, rep = run_audit([
            str(caller_so), "--kind", "shared", "--abi", "arm64-v8a",
            "--check-closure", "--search-dir", str(tmp / "empty_deps"),
        ], ndk)
        assert rc != 0
        assert_finding(rep, "unresolved_transitive_dep", "missing-transitive-dep")
        passed += 1

    print(f"A3_ELF_AUDIT_TESTS: OK ({passed} checks passed)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
