"""P09 end-to-end PGO round-trip, cache isolation (D19), validation,
project-mode parity, and full LTO alias/parity tests.

Usage:
    python -I tests/test_p09_pgo_and_lto.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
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
    "LLVM_PROFILE_FILE",
    "AGNI_INTERNAL_EMIT_OPT_IR",
    "AGNI_INTERNAL_OPT_REPORT",
    "AGNI_INTERNAL_EMIT_ASM",
    "AGNI_PGO_MODE",
)

_PGO_APP_SRC = """module main;
import std::env;
import std::io;

@codegen::noinline
fn hot_path(x: i32): i32 {
    var acc: i32 = x +% 17;
    acc = (acc *% 31) ^ (acc >> 3);
    return acc +% 5;
}

@codegen::noinline
fn cold_path(x: i32): i32 {
    var acc: i32 = x ^ 0x55aa;
    for (var k: i32 = 0; k < 4; k += 1) {
        acc = (acc *% 131) +% (k *% 7) +% 3;
    }
    return acc;
}

@codegen::noinline
fn dispatch(mode: i32, x: i32): i32 {
    if (mode == 0) {
        return hot_path(x);
    } else {
        return cold_path(x);
    }
}

fn read_mode(): i32 {
    match env::var_os("AGNI_PGO_MODE") {
        ok(v) => {
            if let s = &v {
                let b = s.as_bytes();
                if (b.len() > 0 && b[0] == 49) {
                    return 1;
                }
            }
            return 0;
        },
        err(_) => {
            return 0;
        },
    }
}

fn main(): i32 {
    let base_mode: i32 = read_mode();
    let alt_mode: i32 = if (base_mode == 0) { 1 } else { 0 };
    var acc: i32 = 19;
    for (var i: i32 = 0; i < 100000; i += 1) {
        let mode: i32 = if (i < 10) { alt_mode } else { base_mode };
        acc = acc +% dispatch(mode, i +% acc);
    }
    discard io::println($"{acc}");
    return 0;
}
"""

_LTO_HELPER_SRC = """module helper;

@codegen::noinline
pub fn mix(x: i32, y: i32): i32 {
    var acc: i32 = x ^ (y *% 37);
    for (var i: i32 = 0; i < 8; i += 1) {
        acc = (acc *% 1103515245 +% 12345) ^ (i *% 29);
    }
    return acc;
}

@codegen::noinline
pub fn fold_pair(a: i32, b: i32): i32 {
    let m = mix(a, b);
    if ((m & 1) == 0) {
        return m +% (a *% 3) -% b;
    }
    return m -% (b *% 5) +% a;
}
"""

_LTO_MAIN_SRC = """module main;
import helper;
import std::io;

fn main(): i32 {
    var acc: i32 = 42;
    for (var i: i32 = 0; i < 200; i += 1) {
        acc = acc +% helper::fold_pair(acc, i);
    }
    discard io::println($"{acc}");
    return 0;
}
"""


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p09_pgo_and_lto_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p09_pgo_and_lto_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT
    raise RuntimeError(
        "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
    )


def _resolve_llvm_profdata() -> Path:
    candidates: list[str] = []
    env_tool = os.environ.get("AGNI_LLVM_PROFDATA")
    if env_tool:
        candidates.append(env_tool)
    for name in ("llvm-profdata", "llvm-profdata-23"):
        which_tool = shutil.which(name)
        if which_tool:
            candidates.append(which_tool)
    candidates.extend(
        [
            r"C:\Program Files\LLVM\bin\llvm-profdata.exe",
            "/usr/lib/llvm-23/bin/llvm-profdata",
        ]
    )
    for raw in candidates:
        path = Path(raw)
        if path.is_file():
            return path.resolve()
    raise RuntimeError(
        "llvm-profdata not found; checked: " + ", ".join(candidates)
    )


def _extract_ir_function(ir_text: str, name_fragment: str) -> tuple[str, str]:
    escaped = re.escape(name_fragment)
    pattern = re.compile(
        rf'^(define [^\n]*(?:@|\$|\.|"){escaped}"?\s*\([^\n]*\{{.*?^\}})',
        re.M | re.S,
    )
    match = pattern.search(ir_text)
    if not match:
        raise AssertionError(
            f"Could not locate LLVM IR function matching {name_fragment!r}"
        )
    body = match.group(1)
    header = body.split("\n", 1)[0]
    return header, body


def _read_opt_ir(report_data: dict[str, object], opt_ir_dir: Path) -> str:
    paths: list[Path] = []
    listed = report_data.get("opt_ir_outputs")
    if isinstance(listed, list):
        for entry in listed:
            p = Path(str(entry))
            if p.is_file():
                paths.append(p)
    if not paths and opt_ir_dir.is_dir():
        paths = sorted(opt_ir_dir.rglob("*.ll"))
    elif not paths and opt_ir_dir.is_file():
        paths = [opt_ir_dir]
    if not paths:
        raise AssertionError(
            f"No optimized LLVM IR files found in report or {opt_ir_dir}"
        )
    chunks: list[str] = []
    for p in paths:
        chunks.append(f"; === {p.name} ===\n")
        chunks.append(p.read_text(encoding="utf-8", errors="replace"))
    return "".join(chunks)


def _extract_branch_weights(ir_text: str) -> list[tuple[int, ...]]:
    weights: list[tuple[int, ...]] = []
    for match in re.finditer(
        r'!\{\s*!"branch_weights"\s*,\s*([^}]+)\}', ir_text
    ):
        nums = tuple(int(n) for n in re.findall(r"\bi\d+\s+(\d+)", match.group(1)))
        if nums:
            weights.append(nums)
    return weights


def _extract_function_branch_weights(
    ir_text: str, name_fragment: str
) -> list[tuple[int, ...]]:
    sections = re.split(r"(?=^; === [^\n]+ ===\n)", ir_text, flags=re.M)
    for section in sections:
        try:
            _, body = _extract_ir_function(section, name_fragment)
        except AssertionError:
            continue
        prof_ids = set(re.findall(r"!prof\s+!(\d+)", body))
        weights: list[tuple[int, ...]] = []
        for prof_id in sorted(prof_ids, key=int):
            match = re.search(
                rf'^!{prof_id}\s*=\s*!\{{\s*!"branch_weights"\s*,\s*([^}}]+)\}}',
                section,
                re.M,
            )
            if not match:
                continue
            nums = tuple(int(n) for n in re.findall(r"\bi\d+\s+(\d+)", match.group(1)))
            if nums:
                weights.append(nums)
        return weights
    raise AssertionError(
        f"Could not locate LLVM IR function matching {name_fragment!r}"
    )


class PgoAndLtoTests(unittest.TestCase):
    agni: Path
    profdata_tool: Path
    work_root: Path
    case_dir: Path
    std_cache: Path
    _seq: int = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.agni, cls.work_root = _resolve_config()
        cls.profdata_tool = _resolve_llvm_profdata()

    def setUp(self) -> None:
        self.case_dir = self.work_root / self._testMethodName
        if self.case_dir.exists():
            shutil.rmtree(self.case_dir)
        self.case_dir.mkdir(parents=True)
        self.std_cache = self.case_dir / "std-cache"
        self.std_cache.mkdir()
        self._seq = 0

    def _make_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = os.environ.copy()
        for key in _CLEAN_ENV_KEYS:
            env.pop(key, None)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_STD_CACHE"] = str(self.std_cache)
        if extra:
            env.update(extra)
        return env

    def _write_file(self, rel_path: str, content: str) -> Path:
        path = self.case_dir / rel_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        return path

    def _build_file(
        self,
        src: Path,
        tag: str,
        *,
        cache_root: Path,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str] | None = None,
        expect_ok: bool = True,
    ) -> tuple[subprocess.CompletedProcess[str], Path]:
        self._seq += 1
        out_exe = self.case_dir / f"{self._seq:02d}_{tag}{EXE_EXT}"
        cmd = [
            str(self.agni),
            "build",
            str(src),
            "-o",
            str(out_exe),
            "--cache-root",
            str(cache_root),
            "--no-daemon",
            "--release",
            "--debug=none",
        ]
        if extra_args:
            cmd.extend(extra_args)
        proc = subprocess.run(
            cmd,
            cwd=str(src.parent),
            env=self._make_env(extra_env),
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
                f"{tag} build failed:\nCMD: {' '.join(cmd)}\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
        return proc, out_exe

    def _merge_profiles(self, profraws: list[Path], out_profdata: Path) -> Path:
        self.assertTrue(profraws, "Expected at least one .profraw file to merge")
        cmd = [
            str(self.profdata_tool),
            "merge",
            f"-output={out_profdata}",
            *[str(p) for p in profraws],
        ]
        proc = subprocess.run(
            cmd,
            env=self._make_env(),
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
            f"llvm-profdata merge failed:\nCMD: {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        self.assertTrue(out_profdata.is_file() and out_profdata.stat().st_size > 0)
        return out_profdata

    def _run_exe(
        self,
        exe: Path,
        *,
        cwd: Path,
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        proc = subprocess.run(
            [str(exe)],
            cwd=str(cwd),
            env=self._make_env(extra_env),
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
            f"{exe.name} exited {proc.returncode}:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        return proc

    def test_01_full_pgo_roundtrip_concurrent_train_and_ir_consumption(self) -> None:
        src = self._write_file("app.agni", _PGO_APP_SRC)
        shared_cache = self.case_dir / "shared-cache"
        prof_dir = self.case_dir / "profiles"
        prof_dir.mkdir()

        _, base_exe = self._build_file(src, "baseline", cache_root=shared_cache)
        base_cwd = self.case_dir / "run_base"
        base_cwd.mkdir()
        base_run = self._run_exe(base_exe, cwd=base_cwd)

        _, gen_exe = self._build_file(
            src,
            "pgo_gen",
            cache_root=shared_cache,
            extra_args=[f"--pgo-generate={prof_dir}"],
        )

        # Run TWO instrumented instances concurrently and verify distinct .profraw outputs.
        train_cwd = self.case_dir / "run_train"
        train_cwd.mkdir()
        train_env = self._make_env({"AGNI_PGO_MODE": "0"})
        p1 = subprocess.Popen(
            [str(gen_exe)],
            cwd=str(train_cwd),
            env=train_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        p2 = subprocess.Popen(
            [str(gen_exe)],
            cwd=str(train_cwd),
            env=train_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        out1, err1 = p1.communicate(timeout=60)
        out2, err2 = p2.communicate(timeout=60)
        self.assertEqual(p1.returncode, 0, f"train run 1 failed: {err1}")
        self.assertEqual(p2.returncode, 0, f"train run 2 failed: {err2}")
        self.assertEqual(out1, base_run.stdout)
        self.assertEqual(out2, base_run.stdout)

        profraws = sorted(prof_dir.glob("*.profraw"))
        self.assertEqual(
            len(profraws),
            2,
            f"Expected 2 distinct .profraw files from concurrent runs, got: {profraws}",
        )
        self.assertEqual(len({p.name for p in profraws}), 2)
        for p in profraws:
            self.assertGreater(p.stat().st_size, 0, f"Empty profraw: {p}")

        profdata = self._merge_profiles(profraws, self.case_dir / "merged.profdata")

        report_path = self.case_dir / "pgo_use_report.json"
        opt_ir_dir = self.case_dir / "opt_ir"
        opt_ir_dir.mkdir()
        _, use_exe = self._build_file(
            src,
            "pgo_use",
            cache_root=shared_cache,
            extra_args=[
                f"--pgo-use={profdata}",
                f"--optimization-report={report_path}",
                "--format",
                "json",
            ],
            extra_env={"AGNI_INTERNAL_EMIT_OPT_IR": str(opt_ir_dir)},
        )

        # Deployment run: fresh cwd with no LLVM_PROFILE_FILE must emit zero .profraw files.
        deploy_cwd = self.case_dir / "run_deploy"
        deploy_cwd.mkdir()
        profraws_before = sorted(prof_dir.glob("*.profraw"))
        use_run = self._run_exe(use_exe, cwd=deploy_cwd)
        self.assertEqual(use_run.stdout, base_run.stdout)
        self.assertEqual(list(deploy_cwd.rglob("*.profraw")), [])
        self.assertEqual(sorted(prof_dir.glob("*.profraw")), profraws_before)

        # Prove real profile consumption via optimization report provenance and optimized IR.
        report_data = json.loads(report_path.read_text(encoding="utf-8"))
        provenance = str(report_data.get("profile_provenance", ""))
        self.assertTrue(
            provenance.startswith("pgo-use:"),
            f"Expected profile_provenance to start with 'pgo-use:', got {provenance!r}",
        )
        opt_ir = _read_opt_ir(report_data, opt_ir_dir)
        self.assertIn("!prof", opt_ir, "Expected !prof metadata in PGO-use optimized IR")
        self.assertTrue(
            "branch_weights" in opt_ir or "function_entry_count" in opt_ir,
            "Expected branch_weights or function_entry_count in PGO-use optimized IR",
        )

    def test_02_cache_isolation_and_same_path_profdata_replacement(self) -> None:
        src = self._write_file("app_cache.agni", _PGO_APP_SRC)
        shared_cache = self.case_dir / "shared-cache"
        prof_dir_a = self.case_dir / "prof_a"
        prof_dir_b = self.case_dir / "prof_b"
        prof_dir_a.mkdir()
        prof_dir_b.mkdir()

        # (a) Normal --release build.
        _, base_exe = self._build_file(src, "normal", cache_root=shared_cache)
        run_cwd = self.case_dir / "run_cwd"
        run_cwd.mkdir()
        base_a = self._run_exe(base_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "0"})
        base_b = self._run_exe(base_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "1"})

        # (b) --pgo-generate build sharing the same cache root.
        _, gen_a_exe = self._build_file(
            src,
            "gen_a",
            cache_root=shared_cache,
            extra_args=[f"--pgo-generate={prof_dir_a}"],
        )
        gen_a_out = self._run_exe(gen_a_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "0"})
        self.assertEqual(gen_a_out.stdout, base_a.stdout)
        profdata_a = self._merge_profiles(
            sorted(prof_dir_a.glob("*.profraw")), self.case_dir / "workload_a.profdata"
        )

        # Generate workload B profile (swapped hot/cold branch behavior).
        _, gen_b_exe = self._build_file(
            src,
            "gen_b",
            cache_root=shared_cache,
            extra_args=[f"--pgo-generate={prof_dir_b}"],
        )
        gen_b_out = self._run_exe(gen_b_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "1"})
        self.assertEqual(gen_b_out.stdout, base_b.stdout)
        profdata_b = self._merge_profiles(
            sorted(prof_dir_b.glob("*.profraw")), self.case_dir / "workload_b.profdata"
        )

        # (c) First --pgo-use with shared.profdata containing workload A.
        shared_profdata = self.case_dir / "shared.profdata"
        shutil.copyfile(profdata_a, shared_profdata)

        rep_a = self.case_dir / "rep_a.json"
        ir_dir_a = self.case_dir / "opt_ir_a"
        ir_dir_a.mkdir()
        _, use_a_exe = self._build_file(
            src,
            "use_a",
            cache_root=shared_cache,
            extra_args=[
                f"--pgo-use={shared_profdata}",
                f"--optimization-report={rep_a}",
            ],
            extra_env={"AGNI_INTERNAL_EMIT_OPT_IR": str(ir_dir_a)},
        )
        use_a_out = self._run_exe(use_a_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "0"})
        self.assertEqual(use_a_out.stdout, base_a.stdout)
        rep_a_data = json.loads(rep_a.read_text(encoding="utf-8"))
        ir_a = _read_opt_ir(rep_a_data, ir_dir_a)

        # (d) Overwrite shared.profdata AT THE EXACT SAME PATH with workload B.
        shutil.copyfile(profdata_b, shared_profdata)
        self.assertEqual(shared_profdata.read_bytes(), profdata_b.read_bytes())

        timings_b = self.case_dir / "timings_b.json"
        rep_b = self.case_dir / "rep_b.json"
        ir_dir_b = self.case_dir / "opt_ir_b"
        ir_dir_b.mkdir()
        _, use_b_exe = self._build_file(
            src,
            "use_b",
            cache_root=shared_cache,
            extra_args=[
                f"--pgo-use={shared_profdata}",
                "--timings",
                str(timings_b),
                f"--optimization-report={rep_b}",
            ],
            extra_env={"AGNI_INTERNAL_EMIT_OPT_IR": str(ir_dir_b)},
        )
        use_b_out = self._run_exe(use_b_exe, cwd=run_cwd, extra_env={"AGNI_PGO_MODE": "1"})
        self.assertEqual(use_b_out.stdout, base_b.stdout)

        timings_data = json.loads(timings_b.read_text(encoding="utf-8"))
        cgus_built = int(timings_data.get("counters", {}).get("cgus_built", 0))
        self.assertGreater(
            cgus_built,
            0,
            f"Same-path .profdata replacement failed to invalidate cache: {timings_data}",
        )

        rep_b_data = json.loads(rep_b.read_text(encoding="utf-8"))
        self.assertNotEqual(
            rep_a_data.get("profile_provenance"),
            rep_b_data.get("profile_provenance"),
            "Expected profile_provenance digest to change after same-path replacement",
        )
        ir_b = _read_opt_ir(rep_b_data, ir_dir_b)
        weights_a = _extract_function_branch_weights(ir_a, "dispatch")
        weights_b = _extract_function_branch_weights(ir_b, "dispatch")
        if not weights_a and not weights_b:
            weights_a = _extract_branch_weights(ir_a)
            weights_b = _extract_branch_weights(ir_b)
        self.assertTrue(weights_a, "Expected branch_weights metadata in workload A opt IR")
        self.assertTrue(weights_b, "Expected branch_weights metadata in workload B opt IR")
        self.assertNotEqual(
            weights_a,
            weights_b,
            f"Expected !prof branch_weights to differ between workloads A and B:\n"
            f"A={weights_a}\nB={weights_b}",
        )

    def test_03_validation_and_error_handling(self) -> None:
        src = self._write_file(
            "simple.agni",
            "module main;\nfn main(): i32 { return 0; }\n",
        )
        cache_root = self.case_dir / "val-cache"
        prof_dir = self.case_dir / "val-prof"
        prof_dir.mkdir()
        missing_prof = self.case_dir / "does_not_exist.profdata"
        empty_prof = self._write_file("empty.profdata", "")
        corrupt_prof = self.case_dir / "corrupt.profdata"
        corrupt_prof.write_bytes(b"NOT_A_VALID_LLVM_PROFDATA_FILE\x00\x01\x02\x03")

        # Mutually exclusive: --pgo-generate + --pgo-use.
        both_proc, _ = self._build_file(
            src,
            "both",
            cache_root=cache_root,
            extra_args=[f"--pgo-generate={prof_dir}", f"--pgo-use={corrupt_prof}"],
            expect_ok=False,
        )
        self.assertNotEqual(both_proc.returncode, 0)
        self.assertIn("E0005", both_proc.stdout + both_proc.stderr)

        # Missing, empty, and corrupted --pgo-use files.
        for label, bad_path in (
            ("missing", missing_prof),
            ("empty", empty_prof),
            ("corrupt", corrupt_prof),
        ):
            with self.subTest(case=label):
                proc, _ = self._build_file(
                    src,
                    f"use_{label}",
                    cache_root=cache_root,
                    extra_args=[f"--pgo-use={bad_path}"],
                    expect_ok=False,
                )
                self.assertNotEqual(
                    proc.returncode,
                    0,
                    f"Expected non-zero exit for --pgo-use {label} file",
                )

        # --pgo-generate on `check`.
        check_proc = subprocess.run(
            [
                str(self.agni),
                "check",
                str(src),
                "--cache-root",
                str(cache_root),
                "--no-daemon",
                f"--pgo-generate={prof_dir}",
            ],
            cwd=str(src.parent),
            env=self._make_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
            check=False,
        )
        self.assertNotEqual(check_proc.returncode, 0, "check must reject --pgo-generate")

        # Incompatible build flags with --pgo-generate.
        incompatible_cases = (
            ("opt0", ["--opt-level=0"]),
            ("lto_full", ["--lto=full"]),
            ("sanitize_asan", ["--sanitize=address"]),
            ("emit_obj", ["--emit-obj"]),
        )
        for label, flags in incompatible_cases:
            with self.subTest(case=label):
                proc, _ = self._build_file(
                    src,
                    f"gen_{label}",
                    cache_root=cache_root,
                    extra_args=[f"--pgo-generate={prof_dir}", *flags],
                    expect_ok=False,
                )
                self.assertNotEqual(
                    proc.returncode,
                    0,
                    f"Expected non-zero exit for --pgo-generate with {flags}",
                )

    def test_04_project_mode_parity(self) -> None:
        proj_dir = self.case_dir / "pgo_proj"
        manifest = self._write_file(
            "pgo_proj/agni.toml",
            '[package]\nname = "pgo_proj"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        )
        self._write_file("pgo_proj/src/main.agni", _PGO_APP_SRC)
        proj_cache = self.case_dir / "proj-cache"
        prof_dir = self.case_dir / "proj-prof"
        prof_dir.mkdir()
        exe_path = proj_dir / ".agni" / "build" / "release" / f"pgo_proj{EXE_EXT}"

        def build_project(extra: list[str], tag: str) -> None:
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
                str(proj_cache),
                *extra,
            ]
            proc = subprocess.run(
                cmd,
                cwd=str(proj_dir),
                env=self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=180,
                check=False,
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"project {tag} failed:\nCMD: {' '.join(cmd)}\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            self.assertTrue(exe_path.is_file(), f"Missing built exe: {exe_path}")

        build_project([], "baseline")
        base_cwd = self.case_dir / "proj_run_base"
        base_cwd.mkdir()
        base_run = self._run_exe(exe_path, cwd=base_cwd)

        build_project([f"--pgo-generate={prof_dir}"], "pgo_generate")
        train_cwd = self.case_dir / "proj_run_train"
        train_cwd.mkdir()
        gen_run = self._run_exe(exe_path, cwd=train_cwd)
        self.assertEqual(gen_run.stdout, base_run.stdout)

        profraws = sorted(prof_dir.glob("*.profraw"))
        self.assertGreaterEqual(len(profraws), 1, "Expected .profraw from project run")
        profdata = self._merge_profiles(profraws, self.case_dir / "proj.profdata")

        build_project([f"--pgo-use={profdata}"], "pgo_use")
        deploy_cwd = self.case_dir / "proj_run_deploy"
        deploy_cwd.mkdir()
        profraws_before = sorted(prof_dir.glob("*.profraw"))
        use_run = self._run_exe(exe_path, cwd=deploy_cwd)
        self.assertEqual(use_run.stdout, base_run.stdout)
        self.assertEqual(list(deploy_cwd.rglob("*.profraw")), [])
        self.assertEqual(sorted(prof_dir.glob("*.profraw")), profraws_before)

    def test_05_full_lto_and_thin_alias_warning(self) -> None:
        self._write_file("helper.agni", _LTO_HELPER_SRC)
        main_src = self._write_file("main.agni", _LTO_MAIN_SRC)
        cache_root = self.case_dir / "lto-cache"
        run_cwd = self.case_dir / "lto_run"
        run_cwd.mkdir()

        outputs: dict[str, str] = {}
        for mode in ("off", "full", "thin"):
            proc, exe = self._build_file(
                main_src,
                f"lto_{mode}",
                cache_root=cache_root,
                extra_args=[f"--lto={mode}"],
            )
            if mode == "thin":
                combined = (proc.stdout + proc.stderr).lower()
                self.assertIn("--lto=thin", combined)
                self.assertIn("full lto", combined)
                self.assertIn("alias", combined)
            run_proc = self._run_exe(exe, cwd=run_cwd)
            outputs[mode] = run_proc.stdout

        self.assertEqual(outputs["full"], outputs["off"])
        self.assertEqual(outputs["thin"], outputs["off"])


def main() -> int:
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-"):
        AGNI_BIN = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-"):
        WORK_ROOT = Path(args.pop(0)).resolve()
        WORK_ROOT.mkdir(parents=True, exist_ok=True)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(PgoAndLtoTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
