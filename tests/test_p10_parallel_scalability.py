"""P10 parallel scalability, determinism across job counts and kill switches,
0.2-detail scheduler trace verification, tight transient memory budget
anti-deadlock test, and concurrent multi-project builds.

Usage:
    python -I tests/test_p10_parallel_scalability.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None

_CLEAN_ENV_KEYS = (
    "AGNI_DAEMON",
    "CRUX_DAEMON",
    "AGNI_INTERNAL_COOP_ADMISSION",
    "AGNI_INTERNAL_MICRO_BATCH",
    "AGNI_INTERNAL_SCHED_TRACE",
    "AGNI_INTERNAL_TRANSIENT_MEM_MIB",
    "AGNI_INTERNAL_TIMINGS_DETAIL",
)

_MODULE_COUNT = 20
_FNS_PER_MODULE = 10


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p10_parallel_scalability_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p10_parallel_scalability_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT
    raise RuntimeError(
        "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
    )


def _generate_project(root: Path, pkg_name: str = "p10_app") -> Path:
    src_dir = root / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    manifest = root / "agni.toml"
    manifest.write_text(
        f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        encoding="utf-8",
    )

    for m in range(_MODULE_COUNT):
        lines = [f"module m{m};", ""]
        for k in range(_FNS_PER_MODULE):
            lines.append("@codegen::noinline")
            lines.append(f"pub fn f{m}_{k}(x: i32): i32 {{")
            if k == 0:
                lines.append(f"    var acc: i32 = x +% {m * 13 + 7};")
                lines.append(f"    acc = (acc *% {(m % 7) * 2 + 3}) ^ (acc >> 2);")
                lines.append(f"    return acc +% {m + 11};")
            else:
                lines.append(f"    let prev: i32 = f{m}_{k - 1}(x +% {k * 5});")
                lines.append(f"    var acc: i32 = prev ^ (x *% {k * 2 + 3});")
                lines.append(f"    acc = (acc +% prev) *% {(k + m) % 5 + 3};")
                lines.append(f"    return acc +% {m + k};")
            lines.append("}")
            lines.append("")
        (src_dir / f"m{m}.agni").write_text("\n".join(lines), encoding="utf-8")

    main_lines = ["module main;"]
    for m in range(_MODULE_COUNT):
        main_lines.append(f"import m{m};")
    main_lines.extend(
        [
            "import std::io;",
            "",
            "fn main(): i32 {",
            "    var acc: i32 = 17;",
        ]
    )
    for m in range(_MODULE_COUNT):
        main_lines.append(f"    acc = acc +% m{m}::f{m}_{_FNS_PER_MODULE - 1}(acc +% {m});")
    main_lines.extend(
        [
            '    discard io::println($"{acc}");',
            "    return 0;",
            "}",
            "",
        ]
    )
    (src_dir / "main.agni").write_text("\n".join(main_lines), encoding="utf-8")
    return manifest


def _generate_error_project(root: Path, pkg_name: str = "p10_err") -> Path:
    src_dir = root / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    manifest = root / "agni.toml"
    manifest.write_text(
        f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        encoding="utf-8",
    )
    for m in range(6):
        if m in (1, 4):
            body = (
                f"module e{m};\n"
                f"pub fn broken_{m}(x: i32): i32 {{\n"
                f'    let wrong: i32 = "not_an_int_{m}";\n'
                f"    return x +% wrong;\n"
                f"}}\n"
            )
        else:
            body = (
                f"module e{m};\n"
                f"pub fn ok_{m}(x: i32): i32 {{\n"
                f"    return x +% {m + 1};\n"
                f"}}\n"
            )
        (src_dir / f"e{m}.agni").write_text(body, encoding="utf-8")
    main_lines = ["module main;"]
    for m in range(6):
        main_lines.append(f"import e{m};")
    main_lines.extend(["", "fn main(): i32 {"])
    for m in range(6):
        fn_name = f"broken_{m}" if m in (1, 4) else f"ok_{m}"
        main_lines.append(f"    let _v{m}: i32 = e{m}::{fn_name}({m});")
    main_lines.extend(["    return 0;", "}", ""])
    (src_dir / "main.agni").write_text("\n".join(main_lines), encoding="utf-8")
    return manifest


def _read_timings_detail(timings_path: Path) -> dict:
    if not timings_path.is_file():
        raise AssertionError(f"Missing timings file: {timings_path}")
    detail_path = timings_path.with_name(timings_path.name + ".detail.json")
    if not detail_path.is_file():
        raise AssertionError(f"Missing companion detail timings file: {detail_path}")
    return json.loads(detail_path.read_text(encoding="utf-8"))


class ParallelScalabilityTests(unittest.TestCase):
    agni: Path
    work_root: Path
    _baseline_stdout: str | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.agni, cls.work_root = _resolve_config()

    def setUp(self) -> None:
        self.case_dir = self.work_root / self._testMethodName
        if self.case_dir.exists():
            shutil.rmtree(self.case_dir)
        self.case_dir.mkdir(parents=True, exist_ok=True)

    def _make_env(self, overrides: dict[str, str] | None = None) -> dict[str, str]:
        env = os.environ.copy()
        for key in _CLEAN_ENV_KEYS:
            env.pop(key, None)
        env["AGNI_DAEMON"] = "off"
        if overrides:
            env.update(overrides)
        return env

    def _build_project(
        self,
        proj_dir: Path,
        manifest: Path,
        cache_dir: Path,
        jobs: int,
        *,
        release: bool = True,
        timings_path: Path | None = None,
        env_overrides: dict[str, str] | None = None,
        expect_ok: bool = True,
    ) -> subprocess.CompletedProcess[str]:
        cmd = [
            str(self.agni),
            "build",
            "--manifest-path",
            str(manifest),
            "--offline",
            "--no-daemon",
            "--cache-dir",
            str(cache_dir),
            "-j",
            str(jobs),
        ]
        if release:
            cmd.extend(["--release", "--debug=none"])
        if timings_path is not None:
            timings_path.parent.mkdir(parents=True, exist_ok=True)
            cmd.extend(["--timings", str(timings_path)])
        proc = subprocess.run(
            cmd,
            cwd=str(proj_dir),
            env=self._make_env(env_overrides),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
            check=False,
        )
        if expect_ok:
            self.assertEqual(
                proc.returncode,
                0,
                f"build failed:\nCMD: {' '.join(cmd)}\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
        return proc

    def _run_exe(self, exe_path: Path, cwd: Path) -> subprocess.CompletedProcess[str]:
        self.assertTrue(exe_path.is_file(), f"Missing built executable: {exe_path}")
        cwd.mkdir(parents=True, exist_ok=True)
        proc = subprocess.run(
            [str(exe_path)],
            cwd=str(cwd),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"executable failed ({exe_path}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        return proc

    def _ensure_baseline(self) -> str:
        if ParallelScalabilityTests._baseline_stdout is not None:
            return ParallelScalabilityTests._baseline_stdout
        proj_dir = self.case_dir / "baseline_proj"
        manifest = _generate_project(proj_dir, "p10_app")
        cache_dir = self.case_dir / "baseline_cache"
        self._build_project(proj_dir, manifest, cache_dir, jobs=1)
        exe = proj_dir / ".agni" / "build" / "release" / f"p10_app{EXE_EXT}"
        run_proc = self._run_exe(exe, self.case_dir / "baseline_run")
        ParallelScalabilityTests._baseline_stdout = run_proc.stdout
        return run_proc.stdout

    def test_01_determinism_across_jobs_and_kill_switches(self) -> None:
        configs: list[tuple[str, int, dict[str, str]]] = [
            ("j1", 1, {}),
            ("j4", 4, {}),
            ("j8", 8, {}),
            ("j8_no_coop", 8, {"AGNI_INTERNAL_COOP_ADMISSION": "off"}),
            ("j8_no_micro_batch", 8, {"AGNI_INTERNAL_MICRO_BATCH": "off"}),
        ]
        outputs: dict[str, str] = {}
        for label, jobs, env_overrides in configs:
            proj_dir = self.case_dir / f"proj_{label}"
            manifest = _generate_project(proj_dir, "p10_app")
            cache_dir = self.case_dir / f"cache_{label}"
            self._build_project(
                proj_dir,
                manifest,
                cache_dir,
                jobs=jobs,
                env_overrides=env_overrides,
            )
            exe = proj_dir / ".agni" / "build" / "release" / f"p10_app{EXE_EXT}"
            outputs[label] = self._run_exe(exe, self.case_dir / f"run_{label}").stdout

        baseline = outputs["j1"]
        self.assertTrue(baseline.strip(), "Expected non-empty runtime stdout")
        for label, out in outputs.items():
            self.assertEqual(out, baseline, f"Runtime stdout mismatch for config {label}")
        ParallelScalabilityTests._baseline_stdout = baseline

        err_diags: dict[str, str] = {}
        for jobs in (1, 8):
            err_dir = self.case_dir / f"err_j{jobs}"
            err_manifest = _generate_error_project(err_dir, "p10_err")
            err_cache = self.case_dir / f"err_cache_j{jobs}"
            proc = self._build_project(
                err_dir,
                err_manifest,
                err_cache,
                jobs=jobs,
                expect_ok=False,
            )
            self.assertNotEqual(proc.returncode, 0, f"Expected error build failure for -j {jobs}")
            combined = (proc.stdout + proc.stderr).replace("\r\n", "\n")
            combined = combined.replace(str(err_dir), "<PROJ>")
            combined = combined.replace(str(err_dir).replace("\\", "/"), "<PROJ>")
            err_diags[f"j{jobs}"] = combined
        self.assertEqual(
            err_diags["j8"],
            err_diags["j1"],
            "Diagnostic output differed between -j 1 and -j 8",
        )

    def test_02_scheduler_trace_detail_json(self) -> None:
        proj_dir = self.case_dir / "proj_trace"
        manifest = _generate_project(proj_dir, "p10_app")
        cache_dir = self.case_dir / "cache_trace"
        timings_path = self.case_dir / "timings" / "trace.json"

        self._build_project(
            proj_dir,
            manifest,
            cache_dir,
            jobs=4,
            release=True,
            timings_path=timings_path,
            env_overrides={
                "AGNI_INTERNAL_SCHED_TRACE": "1",
                "AGNI_INTERNAL_TIMINGS_DETAIL": "1",
            },
        )
        detail = _read_timings_detail(timings_path)
        sched = detail.get("scheduler")
        self.assertIsInstance(sched, dict, f"Missing 'scheduler' in detail JSON: {sorted(detail.keys())}")
        self.assertTrue(sched.get("trace_enabled"), f"Expected trace_enabled == True: {sched!r}")
        self.assertEqual(sched.get("active_cpu_permits"), 0, f"Leaked CPU permits: {sched!r}")
        self.assertEqual(sched.get("active_transient_bytes"), 0, f"Leaked transient bytes: {sched!r}")
        self.assertGreaterEqual(int(sched.get("peak_cpu_permits", 0)), 1, f"Expected peak_cpu_permits >= 1: {sched!r}")

        stages = sched.get("stages")
        self.assertIsInstance(stages, list, f"Missing scheduler.stages list: {sched!r}")
        by_name: dict[str, list[dict]] = {}
        for entry in stages:
            name = entry.get("stage", "")
            by_name.setdefault(name, []).append(entry)

        self.assertIn("bodies", by_name, f"Missing 'bodies' stage: {sorted(by_name.keys())}")
        self.assertIn("borrow", by_name, f"Missing 'borrow' stage: {sorted(by_name.keys())}")
        self.assertIn("link", by_name, f"Missing 'link' stage: {sorted(by_name.keys())}")
        self.assertTrue(
            "codegen_llvm" in by_name or "codegen_fast" in by_name,
            f"Missing codegen stage ('codegen_llvm' or 'codegen_fast'): {sorted(by_name.keys())}",
        )

        batched_bodies = [
            entry
            for entry in by_name["bodies"]
            if entry.get("micro_batched") is True
            and int(entry.get("batches_dispatched", 0)) < int(entry.get("tasks_total", 0))
        ]
        self.assertTrue(
            batched_bodies,
            f"Expected at least one 'bodies' stage with micro_batched=True and batches_dispatched < tasks_total: {by_name['bodies']!r}",
        )

    def test_03_tight_transient_memory_budget_no_deadlock(self) -> None:
        baseline = self._ensure_baseline()
        proj_dir = self.case_dir / "proj_mem"
        manifest = _generate_project(proj_dir, "p10_app")
        cache_dir = self.case_dir / "cache_mem"
        timings_path = self.case_dir / "timings" / "mem.json"

        self._build_project(
            proj_dir,
            manifest,
            cache_dir,
            jobs=8,
            release=True,
            timings_path=timings_path,
            env_overrides={
                "AGNI_INTERNAL_TRANSIENT_MEM_MIB": "64",
                "AGNI_INTERNAL_SCHED_TRACE": "1",
                "AGNI_INTERNAL_TIMINGS_DETAIL": "1",
            },
        )
        exe = proj_dir / ".agni" / "build" / "release" / f"p10_app{EXE_EXT}"
        run_proc = self._run_exe(exe, self.case_dir / "run_mem")
        self.assertEqual(run_proc.stdout, baseline)

        detail = _read_timings_detail(timings_path)
        sched = detail.get("scheduler")
        self.assertIsInstance(sched, dict, f"Missing 'scheduler' in detail JSON: {sorted(detail.keys())}")
        self.assertEqual(sched.get("active_cpu_permits"), 0, f"Leaked CPU permits: {sched!r}")
        self.assertEqual(sched.get("active_transient_bytes"), 0, f"Leaked transient bytes: {sched!r}")
        self.assertGreater(
            int(sched.get("memory_clamped_leases", 0)),
            0,
            f"Expected memory_clamped_leases > 0 under 64 MiB cap: {sched!r}",
        )

    def test_04_concurrent_multi_project_builds(self) -> None:
        count = 4
        procs: list[tuple[int, Path, subprocess.Popen[str]]] = []
        for idx in range(count):
            proj_dir = self.case_dir / f"conc_{idx}"
            manifest = _generate_project(proj_dir, "p10_app")
            cache_dir = self.case_dir / f"conc_cache_{idx}"
            cmd = [
                str(self.agni),
                "build",
                "--manifest-path",
                str(manifest),
                "--offline",
                "--release",
                "--debug=none",
                "--no-daemon",
                "--cache-dir",
                str(cache_dir),
                "-j",
                "4",
            ]
            proc = subprocess.Popen(
                cmd,
                cwd=str(proj_dir),
                env=self._make_env(),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
            procs.append((idx, proj_dir, proc))

        outputs: list[str] = []
        try:
            for idx, proj_dir, proc in procs:
                stdout, stderr = proc.communicate(timeout=180)
                self.assertEqual(
                    proc.returncode,
                    0,
                    f"Concurrent build {idx} failed:\nSTDOUT:\n{stdout}\nSTDERR:\n{stderr}",
                )
                exe = proj_dir / ".agni" / "build" / "release" / f"p10_app{EXE_EXT}"
                outputs.append(self._run_exe(exe, self.case_dir / f"conc_run_{idx}").stdout)
        finally:
            for _, _, proc in procs:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=10)

        self.assertEqual(len(outputs), count)
        for idx, out in enumerate(outputs):
            self.assertEqual(out, outputs[0], f"Concurrent build {idx} stdout mismatch")


def main() -> int:
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-"):
        AGNI_BIN = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-"):
        WORK_ROOT = Path(args.pop(0)).resolve()
        WORK_ROOT.mkdir(parents=True, exist_ok=True)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(ParallelScalabilityTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
