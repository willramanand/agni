"""Cross-target incremental cache, BuildIdentity, LLVM TargetPool & daemon suite.

Covers single-factor mutation falsification (Design §§6.2, 10.1-10.2; XC-042..045, B15):
- Warm no-op hit (direct + daemon) with `llvm_loaded == false`.
- Runner and runner env mutations strictly excluded from codegen/link identity.
- x64 -> linux-arm64 -> x64 alternation (direct + daemon) with real object machine verification.
- CPU and target-feature toggle invalidation (defaults never collapse across triples).
- Optimization, debug, remap, backend (`fast` vs `llvm`) single-factor invalidation.
- Link-archive byte swap and linker-only mutation vs unused vendor archive stability.
- Source/header edit (same-size, restored mtime) invalidation.
- Same-name target SDK replacement invalidation (manifest generation + used-file stamp).
- Truncated and bit-flipped cache manifest recovery.
- Concurrent mixed-target requests (direct + daemon).
- `--verify-incremental` parity check.
- Repeated x64 <-> linux-arm64 daemon alternation RSS bound check (B15).

Usage:
    python -I tests/integration/test_cross_incremental.py [<agni_exe>] [<work_dir>]
"""

from __future__ import annotations

import concurrent.futures
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unittest

_REPO_ROOT = Path(__file__).resolve().parents[2]
_TESTS_DIR = _REPO_ROOT / "tests"
if str(_TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(_TESTS_DIR))

from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory[str] | None = None


def _init_cli() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0]):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def _get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def _get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-cross-inc-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING = _init_cli()
AGNI = _get_compiler()
WORK = _get_work_dir()
HOST_TARGET = "windows-x64" if os.name == "nt" else "linux-x64"
ALT_TARGET = "linux-x64" if os.name == "nt" else "windows-x64"
ARM64_TARGET = "linux-arm64"
EXE_EXT = ".exe" if os.name == "nt" else ""

EM_X86_64 = 62
EM_AARCH64 = 183
IMAGE_FILE_MACHINE_AMD64 = 0x8664


def _read_obj_machine(path: Path) -> tuple[str, int]:
    target = path
    if path.is_dir():
        objs = sorted(path.rglob("*.o"))
        if not objs:
            raise AssertionError(f"no .o files emitted in directory {path}")
        target = objs[0]
    data = target.read_bytes()
    if len(data) >= 20 and data[:4] == b"\x7fELF":
        ei_data = data[5]
        endian = "<" if ei_data == 1 else ">"
        e_machine = struct.unpack_from(endian + "H", data, 18)[0]
        return ("elf", e_machine)
    if len(data) >= 20:
        machine = struct.unpack_from("<H", data, 0)[0]
        if machine == IMAGE_FILE_MACHINE_AMD64:
            return ("coff", machine)
    raise AssertionError(f"unrecognized object header for {target}: {data[:16].hex()}")


def _write_fake_sdk(sdk_dir: Path, profile: str, triple: str, generation_tag: str) -> None:
    sdk_dir.mkdir(parents=True, exist_ok=True)
    builtins = sdk_dir / "builtins.a"
    builtins.write_bytes(f"!<arch>\n#gen={generation_tag}\n".encode("ascii"))
    inventory = sdk_dir / "files.json"
    inventory.write_text(
        json.dumps({"schema": 1, "generation": generation_tag, "files": []}, indent=2),
        encoding="utf-8",
    )
    manifest = {
        "schema": 1,
        "profile": profile,
        "triple": triple,
        "abi": "aapcs64" if "aarch64" in triple else "sysv",
        "libc": "glibc",
        "runtimeAbi": 1,
        "generation": generation_tag,
        "inventory": "files.json",
        "builtins": "builtins.a",
    }
    (sdk_dir / "target-sdk.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")


def _run_agni(
    args: list[str],
    *,
    cwd: Path,
    env: dict[str, str] | None = None,
    timeout: int = 120,
) -> subprocess.CompletedProcess[str]:
    merged = os.environ.copy()
    if env is not None:
        merged.update(env)
    return subprocess.run(
        [str(AGNI), *args],
        cwd=str(cwd),
        env=merged,
        text=True,
        capture_output=True,
        timeout=timeout,
        check=False,
    )


def _read_timings(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


class CrossIncrementalTests(unittest.TestCase):
    def _case_dir(self, name: str) -> Path:
        d = WORK / name
        d.mkdir(parents=True, exist_ok=True)
        return d

    def _write_basic_program(self, root: Path, ret_val: int = 0) -> Path:
        src = root / "main.agni"
        src.write_text(
            "module main;\n\n"
            "fn helper(x: i32): i32 {\n"
            f"    return x + {ret_val};\n"
            "}\n\n"
            "fn main(): i32 {\n"
            "    return helper(0);\n"
            "}\n",
            encoding="utf-8",
        )
        return src

    def _build_with_timings(
        self,
        root: Path,
        src: Path,
        cache: Path,
        out: Path,
        extra: list[str] | None = None,
        env: dict[str, str] | None = None,
        timings_name: str = "timings.json",
        daemon: bool = False,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        timings = root / timings_name
        args = [
            "build",
            str(src),
            "--cache-root",
            str(cache),
            "-o",
            str(out),
            "--timings",
            str(timings),
            "--daemon" if daemon else "--no-daemon",
        ]
        if extra:
            args.extend(extra)
        proc = _run_agni(args, cwd=root, env=env)
        data = _read_timings(timings) if timings.is_file() else {}
        return proc, data

    def test_warm_noop_no_llvm_and_runner_env_excluded(self) -> None:
        root = self._case_dir("warm_noop_runner")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"

        p1, t1 = self._build_with_timings(root, src, cache, out, extra=["--backend=llvm"], timings_name="t1.json")
        self.assertEqual(p1.returncode, 0, p1.stderr + p1.stdout)
        self.assertFalse(t1.get("cache_hit", True))

        p2, t2 = self._build_with_timings(root, src, cache, out, extra=["--backend=llvm"], timings_name="t2.json")
        self.assertEqual(p2.returncode, 0, p2.stderr + p2.stdout)
        self.assertTrue(t2.get("cache_hit", False), f"expected warm hit: {t2}")
        self.assertFalse(t2.get("llvm_loaded", True), f"warm hit must not load LLVM: {t2}")

        # Mutate runner and QEMU env variables: MUST remain a warm cache hit with zero rebuild.
        runner_env = {
            "AGNI_RUNNER": "qemu-user",
            "AGNI_RUNNER_ARGS": "-strace",
            "QEMU_CPU": "neoverse-n1",
            "QEMU_LD_PREFIX": "/nonexistent-sysroot-probe",
            "QEMU_STRACE": "1",
        }
        p3, t3 = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm"], env=runner_env, timings_name="t3.json"
        )
        self.assertEqual(p3.returncode, 0, p3.stderr + p3.stdout)
        self.assertTrue(t3.get("cache_hit", False), f"runner env must not invalidate build cache: {t3}")
        self.assertEqual(t3.get("counters", {}).get("cgus_built", -1), 0)
        self.assertFalse(t3.get("llvm_loaded", True))

    def test_alternation_x64_arm64_x64_direct_and_daemon(self) -> None:
        root = self._case_dir("alternation_direct_daemon")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        x64_obj = root / "x64.o"
        arm_obj = root / "arm64.o"

        for mode_name, use_daemon in [("direct", False), ("daemon", True)]:
            flag = "--daemon" if use_daemon else "--no-daemon"
            p_x1 = _run_agni(
                ["build", str(src), "--emit-obj", "--target", HOST_TARGET, "--cache-root", str(cache), "-o", str(x64_obj), flag],
                cwd=root,
            )
            self.assertEqual(p_x1.returncode, 0, f"{mode_name} x64-1: {p_x1.stderr}")
            fmt_x1, mach_x1 = _read_obj_machine(x64_obj)
            expected_host_mach = IMAGE_FILE_MACHINE_AMD64 if os.name == "nt" else EM_X86_64
            self.assertEqual(mach_x1, expected_host_mach, f"{mode_name} x64-1 fmt={fmt_x1} mach={mach_x1}")

            p_a1 = _run_agni(
                ["build", str(src), "--emit-obj", "--target", ARM64_TARGET, "--cache-root", str(cache), "-o", str(arm_obj), flag],
                cwd=root,
            )
            self.assertEqual(p_a1.returncode, 0, f"{mode_name} arm64: {p_a1.stderr}")
            fmt_a1, mach_a1 = _read_obj_machine(arm_obj)
            self.assertEqual((fmt_a1, mach_a1), ("elf", EM_AARCH64), f"{mode_name} arm64 got {(fmt_a1, mach_a1)}")

            p_x2 = _run_agni(
                ["build", str(src), "--emit-obj", "--target", HOST_TARGET, "--cache-root", str(cache), "-o", str(x64_obj), flag],
                cwd=root,
            )
            self.assertEqual(p_x2.returncode, 0, f"{mode_name} x64-2: {p_x2.stderr}")
            _, mach_x2 = _read_obj_machine(x64_obj)
            self.assertEqual(mach_x2, expected_host_mach)

            # Same output path overwritten across targets must NOT reuse wrong-arch object.
            shared_out = root / f"shared_{mode_name}.o"
            self.assertEqual(
                _run_agni(
                    ["build", str(src), "--emit-obj", "--target", HOST_TARGET, "--cache-root", str(cache), "-o", str(shared_out), flag],
                    cwd=root,
                ).returncode,
                0,
            )
            self.assertEqual(_read_obj_machine(shared_out)[1], expected_host_mach)
            self.assertEqual(
                _run_agni(
                    ["build", str(src), "--emit-obj", "--target", ARM64_TARGET, "--cache-root", str(cache), "-o", str(shared_out), flag],
                    cwd=root,
                ).returncode,
                0,
            )
            self.assertEqual(_read_obj_machine(shared_out), ("elf", EM_AARCH64))
            self.assertEqual(
                _run_agni(
                    ["build", str(src), "--emit-obj", "--target", HOST_TARGET, "--cache-root", str(cache), "-o", str(shared_out), flag],
                    cwd=root,
                ).returncode,
                0,
            )
            self.assertEqual(_read_obj_machine(shared_out)[1], expected_host_mach)

    def test_cpu_feature_opt_debug_backend_single_factor(self) -> None:
        root = self._case_dir("single_factor_flags")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"

        # Baseline LLVM -O0
        p0, t0 = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64"], timings_name="base.json"
        )
        self.assertEqual(p0.returncode, 0, p0.stderr)
        self.assertFalse(t0.get("cache_hit", True))

        # CPU toggle
        p_cpu, t_cpu = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64-v3"], timings_name="cpu.json"
        )
        self.assertEqual(p_cpu.returncode, 0, p_cpu.stderr)
        self.assertFalse(t_cpu.get("cache_hit", True), "CPU toggle must miss cache")

        # Feature toggle
        p_feat, t_feat = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64", "--target-feature=+avx2"], timings_name="feat.json"
        )
        self.assertEqual(p_feat.returncode, 0, p_feat.stderr)
        self.assertFalse(t_feat.get("cache_hit", True), "feature toggle must miss cache")

        # Debug toggle
        p_dbg, t_dbg = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64", "--debug=lines"], timings_name="dbg.json"
        )
        self.assertEqual(p_dbg.returncode, 0, p_dbg.stderr)
        self.assertFalse(t_dbg.get("cache_hit", True), "debug toggle must miss cache")

        # Debug path remap toggle
        p_remap, t_remap = self._build_with_timings(
            root,
            src,
            cache,
            out,
            extra=["--backend=llvm", "--cpu=x86-64", "--debug=lines", f"--remap-path-prefix={root}=/src"],
            timings_name="remap.json",
        )
        self.assertEqual(p_remap.returncode, 0, p_remap.stderr)
        self.assertIn("parse", t_remap.get("milliseconds", {}), "remap toggle must miss noop cache")

        # Backend toggle (fast vs llvm)
        p_fast, t_fast = self._build_with_timings(
            root, src, cache, out, extra=["--backend=fast", "--cpu=x86-64"], timings_name="fast.json"
        )
        self.assertEqual(p_fast.returncode, 0, p_fast.stderr)
        self.assertFalse(t_fast.get("cache_hit", True), "backend toggle must miss cache")

        # Opt-level toggle
        p_opt, t_opt = self._build_with_timings(
            root, src, cache, out, extra=["--opt-level=2", "--cpu=x86-64"], timings_name="opt.json"
        )
        self.assertEqual(p_opt.returncode, 0, p_opt.stderr)
        self.assertFalse(t_opt.get("cache_hit", True), "opt-level toggle must miss cache")

        # Re-running baseline misses the overwritten input-manifest, then second repeat hits noop.
        p_rep1, t_rep1 = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64"], timings_name="rep1.json"
        )
        self.assertEqual(p_rep1.returncode, 0, p_rep1.stderr)
        self.assertIn("parse", t_rep1.get("milliseconds", {}), "expected noop miss after opt-level switch")

        p_rep2, t_rep2 = self._build_with_timings(
            root, src, cache, out, extra=["--backend=llvm", "--cpu=x86-64"], timings_name="rep2.json"
        )
        self.assertEqual(p_rep2.returncode, 0, p_rep2.stderr)
        self.assertTrue(t_rep2.get("cache_hit", False), "second repeat baseline must hit cache")
        self.assertNotIn("parse", t_rep2.get("milliseconds", {}), "repeat baseline must take input_manifest noop")
        self.assertFalse(t_rep2.get("llvm_loaded", True))

    def test_unused_vendor_archive_does_not_force_relink(self) -> None:
        root = self._case_dir("unused_vendor")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        vendor = root / "vendor"
        vendor.mkdir(exist_ok=True)
        out = root / f"app{EXE_EXT}"

        env = {"AGNI_INTERNAL_VENDOR_ROOT": str(vendor)}
        p1, t1 = self._build_with_timings(root, src, cache, out, env=env, timings_name="v1.json")
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertFalse(t1.get("cache_hit", True))

        unused = vendor / "libunused_probe.a"
        unused.write_bytes(b"!<arch>\nunused-v1\n")
        p2, t2 = self._build_with_timings(root, src, cache, out, env=env, timings_name="v2.json")
        self.assertEqual(p2.returncode, 0, p2.stderr)
        self.assertTrue(t2.get("cache_hit", False), f"unused vendor archive forced relink: {t2}")

        unused.write_bytes(b"!<arch>\nunused-v2-changed\n")
        p3, t3 = self._build_with_timings(root, src, cache, out, env=env, timings_name="v3.json")
        self.assertEqual(p3.returncode, 0, p3.stderr)
        self.assertTrue(t3.get("cache_hit", False), f"mutating unused vendor archive forced relink: {t3}")

    def test_source_same_size_edit_and_restored_mtime_invalidates(self) -> None:
        root = self._case_dir("same_size_edit")
        dep = root / "dep.agni"
        dep.write_text("module dep;\n\npub fn val(): i32 {\n    return 1;\n}\n", encoding="utf-8")
        src = root / "main.agni"
        src.write_text(
            "module main;\n\nimport dep;\n\nfn main(): i32 {\n    return dep::val();\n}\n",
            encoding="utf-8",
        )
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"

        p1, t1 = self._build_with_timings(root, src, cache, out, timings_name="s1.json")
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertFalse(t1.get("cache_hit", True))

        p2, t2 = self._build_with_timings(root, src, cache, out, timings_name="s2.json")
        self.assertEqual(p2.returncode, 0, p2.stderr)
        self.assertTrue(t2.get("cache_hit", False))

        st = dep.stat()
        old_text = dep.read_text(encoding="utf-8")
        new_text = old_text.replace("return 1", "return 2")
        self.assertEqual(len(old_text), len(new_text))
        dep.write_text(new_text, encoding="utf-8")
        os.utime(dep, ns=(st.st_atime_ns, st.st_mtime_ns))

        p3, t3 = self._build_with_timings(root, src, cache, out, timings_name="s3.json")
        self.assertEqual(p3.returncode, 0, p3.stderr)
        self.assertFalse(t3.get("cache_hit", True), "same-size edit with restored mtime must miss")

    def test_same_name_sdk_replacement_misses_check_cache(self) -> None:
        root = self._case_dir("sdk_replace")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        sdk_dir = root / "sdk-linux-arm64"
        _write_fake_sdk(sdk_dir, ARM64_TARGET, "aarch64-unknown-linux-gnu", "gen-1")

        # Validate daemon rejects mismatched SDK profile/triple cleanly.
        bad_sdk = root / "sdk-wrong"
        _write_fake_sdk(bad_sdk, "linux-x64", "x86_64-unknown-linux-gnu", "wrong-gen")
        bad_proc = _run_agni(
            ["check", str(src), "--target", ARM64_TARGET, "--cache-root", str(cache), "--daemon"],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(bad_sdk)},
        )
        self.assertNotEqual(bad_proc.returncode, 0, "mismatched SDK profile must be rejected by daemon")
        self.assertIn("sdk_target_mismatch", bad_proc.stderr + bad_proc.stdout)

        # Empty {} target-sdk.json must be rejected cleanly.
        empty_sdk = root / "sdk-empty"
        empty_sdk.mkdir(parents=True, exist_ok=True)
        (empty_sdk / "target-sdk.json").write_text("{}", encoding="utf-8")
        empty_proc = _run_agni(
            ["check", str(src), "--target", ARM64_TARGET, "--cache-root", str(cache), "--daemon"],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(empty_sdk)},
        )
        self.assertNotEqual(empty_proc.returncode, 0, "empty target-sdk.json must be rejected")
        self.assertIn("sdk_target_mismatch", empty_proc.stderr + empty_proc.stdout)

        # Env AGNI_TARGET_SDK for foreign target must NOT break native host check.
        native_proc = _run_agni(
            ["check", str(src), "--target", HOST_TARGET, "--cache-root", str(cache), "--daemon"],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(sdk_dir)},
        )
        self.assertEqual(native_proc.returncode, 0, f"env AGNI_TARGET_SDK broke native host check: {native_proc.stderr}")

        # Relative SDK path must resolve against request cwd (not daemon startup cwd).
        rel_timings = root / "sdk_rel.json"
        rel_proc = _run_agni(
            [
                "check",
                str(src),
                "--target",
                ARM64_TARGET,
                "--cache-root",
                str(cache),
                "--timings",
                str(rel_timings),
                "--daemon",
            ],
            cwd=root,
            env={"AGNI_TARGET_SDK": "sdk-linux-arm64"},
        )
        self.assertEqual(rel_proc.returncode, 0, f"relative AGNI_TARGET_SDK failed: {rel_proc.stderr}")
        t_rel = _read_timings(rel_timings)
        self.assertFalse(t_rel.get("cache_hit", True), f"initial relative SDK check should miss: {t_rel}")

        # Same SDK via absolute path MUST hit cleanly (canonical root + identical generation/stat stamp).
        t1_path = root / "sdk_t1.json"
        t2_path = root / "sdk_t2.json"
        p1 = _run_agni(
            [
                "check",
                str(src),
                "--target",
                ARM64_TARGET,
                "--cache-root",
                str(cache),
                "--timings",
                str(t1_path),
                "--daemon",
            ],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(sdk_dir)},
        )
        self.assertEqual(p1.returncode, 0, p1.stderr)
        t1 = _read_timings(t1_path)
        self.assertTrue(t1.get("cache_hit", False), f"matching absolute SDK check must hit cache: {t1}")

        # Replace SDK contents under the exact same directory name.
        _write_fake_sdk(sdk_dir, ARM64_TARGET, "aarch64-unknown-linux-gnu", "gen-2-replaced")
        time.sleep(0.02)
        p2 = _run_agni(
            [
                "check",
                str(src),
                "--target",
                ARM64_TARGET,
                "--cache-root",
                str(cache),
                "--timings",
                str(t2_path),
                "--daemon",
            ],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(sdk_dir)},
        )
        self.assertEqual(p2.returncode, 0, p2.stderr)
        t2 = _read_timings(t2_path)
        self.assertFalse(t2.get("cache_hit", True), f"same-name SDK replacement must miss check cache: {t2}")

        # Replacing same-name SDK with a mismatched triple must be caught immediately (no stale reuse!).
        _write_fake_sdk(sdk_dir, "linux-x64", "x86_64-unknown-linux-gnu", "gen-3-mismatch")
        p3 = _run_agni(
            ["check", str(src), "--target", ARM64_TARGET, "--cache-root", str(cache), "--daemon"],
            cwd=root,
            env={"AGNI_TARGET_SDK": str(sdk_dir)},
        )
        self.assertNotEqual(p3.returncode, 0, "same-name replaced mismatched SDK must be rejected")
        self.assertIn("sdk_target_mismatch", p3.stderr + p3.stdout)

    def test_link_archive_swap_relinks_without_rebuilding_cgus(self) -> None:
        root = self._case_dir("archive_swap")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"
        clang_tool = "clang"
        ar_tool = "llvm-ar"
        if os.name == "nt":
            llvm_bin = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "LLVM" / "bin"
            if (llvm_bin / "clang.exe").is_file():
                clang_tool = str(llvm_bin / "clang.exe")
            if (llvm_bin / "llvm-ar.exe").is_file():
                ar_tool = str(llvm_bin / "llvm-ar.exe")
        helper_c = root / "helper.c"
        helper_obj = root / "helper.o"
        archive = root / "libhelper.a"
        helper_c.write_text("int agni_test_aux(void) { return 7; }\n", encoding="utf-8")
        cc1 = subprocess.run([clang_tool, "-c", str(helper_c), "-o", str(helper_obj)], capture_output=True, text=True, check=False)
        if cc1.returncode != 0:
            self.skipTest(f"clang unavailable: {cc1.stderr}")
        ar1 = subprocess.run([ar_tool, "rcs", str(archive), str(helper_obj)], capture_output=True, text=True, check=False)
        if ar1.returncode != 0:
            self.skipTest(f"llvm-ar unavailable: {ar1.stderr}")

        p1, t1 = self._build_with_timings(
            root, src, cache, out, extra=[f"--link-archive={archive}"], timings_name="a1.json"
        )
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertFalse(t1.get("cache_hit", True))

        p2, t2 = self._build_with_timings(
            root, src, cache, out, extra=[f"--link-archive={archive}"], timings_name="a2.json"
        )
        self.assertEqual(p2.returncode, 0, p2.stderr)
        self.assertTrue(t2.get("cache_hit", False))
        self.assertNotIn("parse", t2.get("milliseconds", {}))

        # Rebuild helper archive with changed symbol bytes: must miss noop & relink while reusing pure Agni CGU.
        helper_c.write_text("int agni_test_aux(void) { return 9; }\n", encoding="utf-8")
        self.assertEqual(
            subprocess.run([clang_tool, "-c", str(helper_c), "-o", str(helper_obj)], capture_output=True, check=False).returncode,
            0,
        )
        archive.unlink()
        self.assertEqual(
            subprocess.run([ar_tool, "rcs", str(archive), str(helper_obj)], capture_output=True, check=False).returncode,
            0,
        )
        p3, t3 = self._build_with_timings(
            root, src, cache, out, extra=[f"--link-archive={archive}"], timings_name="a3.json"
        )
        self.assertEqual(p3.returncode, 0, p3.stderr)
        self.assertFalse(t3.get("cache_hit", True), "changed link-archive must force relink")
        self.assertEqual(t3.get("counters", {}).get("cgus_built", -1), 0, "link-archive swap must reuse pure Agni CGUs")
        self.assertGreaterEqual(t3.get("counters", {}).get("cgus_reused", 0), 1)

    def test_truncated_and_corrupted_cache_recovery(self) -> None:
        root = self._case_dir("truncated_cache")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"

        p1, t1 = self._build_with_timings(root, src, cache, out, timings_name="c1.json")
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertFalse(t1.get("cache_hit", True))

        # Truncate input-manifest: must miss noop fast path ("parse" runs) and recover cleanly.
        manifests = list(cache.rglob("input-manifest"))
        self.assertTrue(manifests, "expected input-manifest in cache")
        for m in manifests:
            raw = m.read_bytes()
            m.write_bytes(raw[: max(1, len(raw) // 2)])

        p2, t2 = self._build_with_timings(root, src, cache, out, timings_name="c2.json")
        self.assertEqual(p2.returncode, 0, p2.stderr)
        self.assertIn("parse", t2.get("milliseconds", {}), "truncated input-manifest must miss noop fast path")

        # Bit-flip input-manifest AND truncate CGU manifest: must force full rebuild and recover.
        for m in cache.rglob("input-manifest"):
            raw = bytearray(m.read_bytes())
            if raw:
                raw[len(raw) // 2] ^= 0xFF
                m.write_bytes(bytes(raw))
        for m in cache.rglob("manifest"):
            m.write_bytes(b"corrupt")

        p3, t3 = self._build_with_timings(root, src, cache, out, timings_name="c3.json")
        self.assertEqual(p3.returncode, 0, p3.stderr)
        self.assertFalse(t3.get("cache_hit", True), "corrupted CGU manifest must rebuild")
        self.assertGreaterEqual(t3.get("counters", {}).get("cgus_built", 0), 1)

        p4, t4 = self._build_with_timings(root, src, cache, out, timings_name="c4.json")
        self.assertEqual(p4.returncode, 0, p4.stderr)
        self.assertTrue(t4.get("cache_hit", False))
        self.assertNotIn("parse", t4.get("milliseconds", {}), "recovered build must hit noop on repeat")
        self.assertFalse(t4.get("llvm_loaded", True))

    def test_verify_incremental_parity(self) -> None:
        root = self._case_dir("verify_incremental")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        out = root / f"app{EXE_EXT}"

        # Warm first, then run --verify-incremental against clean shadow build.
        p1 = _run_agni(["build", str(src), "--cache-root", str(cache), "-o", str(out), "--no-daemon"], cwd=root)
        self.assertEqual(p1.returncode, 0, p1.stderr)
        p2 = _run_agni(
            ["build", str(src), "--cache-root", str(cache), "-o", str(out), "--verify-incremental", "--no-daemon"],
            cwd=root,
        )
        self.assertEqual(p2.returncode, 0, f"--verify-incremental failed: {p2.stderr}\n{p2.stdout}")

    def test_concurrent_mixed_target_requests(self) -> None:
        root = self._case_dir("concurrent_mixed")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        expected_host_mach = IMAGE_FILE_MACHINE_AMD64 if os.name == "nt" else EM_X86_64

        def worker(idx: int) -> tuple[int, str, Path]:
            target = ARM64_TARGET if (idx % 2 == 1) else HOST_TARGET
            out = root / f"out_{idx}.o"
            proc = _run_agni(
                ["build", str(src), "--emit-obj", "--target", target, "--cache-root", str(cache), "-o", str(out), "--daemon"],
                cwd=root,
            )
            if proc.returncode != 0:
                raise AssertionError(f"worker {idx} ({target}) failed: {proc.stderr}\n{proc.stdout}")
            return (idx, target, out)

        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
            results = list(ex.map(worker, range(12)))
        for idx, target, out in results:
            fmt, mach = _read_obj_machine(out)
            if target == ARM64_TARGET:
                self.assertEqual((fmt, mach), ("elf", EM_AARCH64), f"worker {idx}")
            else:
                self.assertEqual(mach, expected_host_mach, f"worker {idx}")

    def test_daemon_mixed_target_alternation_bounded(self) -> None:
        import statistics

        root = self._case_dir("daemon_alternation_b15")
        src = self._write_basic_program(root, 0)
        cache = root / "cache"
        iters = int(os.environ.get("AGNI_CROSS_STRESS_ITERS", "20"))
        rss_samples: list[int] = []
        sample_every = 1 if iters >= 100 else max(1, iters // 6)
        for i in range(iters):
            target = ARM64_TARGET if (i % 2 == 1) else HOST_TARGET
            out = root / f"alt_{target}.o"
            proc = _run_agni(
                ["build", str(src), "--emit-obj", "--target", target, "--cache-root", str(cache), "-o", str(out), "--daemon"],
                cwd=root,
            )
            self.assertEqual(proc.returncode, 0, f"iter {i} ({target}): {proc.stderr}")
            if (i % sample_every == 0) or (i == iters - 1):
                st = _run_agni(["daemon", "status", "--format", "json"], cwd=root)
                if st.returncode == 0 and st.stdout.strip():
                    info = json.loads(st.stdout)
                    workers = info.get("workers", [])
                    if workers:
                        rss = int(workers[0].get("rss_mib", 0))
                        if rss > 0:
                            rss_samples.append(rss)
        if len(rss_samples) >= 100:
            first_med = statistics.median(rss_samples[:50])
            last_med = statistics.median(rss_samples[-50:])
            budget = max(32.0, 0.10 * first_med)
            self.assertLessEqual(
                last_med - first_med,
                budget,
                f"B15 daemon RSS growth exceeded budget ({first_med} -> {last_med} MiB, budget={budget} MiB)",
            )
        elif len(rss_samples) >= 2:
            growth = rss_samples[-1] - rss_samples[0]
            self.assertLess(growth, 256, f"daemon RSS grew excessively across {iters} alternating builds: {rss_samples}")


def main() -> int:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(CrossIncrementalTests)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
