"""Codegen, optimization, PGO/LTO, parallelism, and daemon integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_daemon_budgets() -> list[tuple[str, type[unittest.TestCase]]]:
    """P04 live daemon budget, isolation, cancellation, and mini-soak tests.

Usage:
    python -I tests/test_p04_daemon_budgets.py <agni_exe> [<work_dir>]
"""


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import time
    import unittest

    EXE_EXT = ".exe" if os.name == "nt" else ""

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
    _TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


    def _resolve_config() -> tuple[Path, Path]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        if AGNI_BIN is not None and WORK_ROOT is not None:
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if len(sys.argv) >= 2 and Path(sys.argv[1]).is_file():
            AGNI_BIN = get_compiler()
            if len(sys.argv) >= 3:
                WORK_ROOT = get_work_dir()
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            else:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p04_daemon_budgets_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        elif env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p04_daemon_budgets_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        else:
            raise RuntimeError(
                "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
            )
        return AGNI_BIN, WORK_ROOT


    def _normalize_stdio(text: str) -> str:
        return text.replace("\r\n", "\n")


    def _make_daemon_env(
        std_cache: Path,
        tag: str,
        *,
        extra: dict[str, str] | None = None,
    ) -> dict[str, str]:
        env = dict(os.environ)
        for key in (
            "AGNI_DAEMON_PROFILE",
            "AGNI_DAEMON_CACHE_BUDGET",
            "AGNI_DAEMON_BUDGET_MODE",
            "AGNI_DAEMON_CACHE_DISABLE",
            "AGNI_DAEMON_MAX_WORKERS",
            "AGNI_INTERNAL_DAEMON_CANCEL_STAGE",
            "AGNI_INTERNAL_TIMINGS_DETAIL",
            "AGNI_NO_INCREMENTAL",
        ):
            env.pop(key, None)
        env["AGNI_DAEMON"] = "1"
        env["AGNI_DAEMON_ID"] = f"p04-{tag}-{os.getpid()}-{time.monotonic_ns()}"
        env["AGNI_DAEMON_IDLE_SECS"] = "30"
        env["AGNI_STD_CACHE"] = str(std_cache)
        if extra:
            env.update(extra)
        return env


    def _daemon_status(agni: Path, env: dict[str, str]) -> dict:
        res = subprocess.run(
            [str(agni), "--daemon-status", "--json"],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )
        if res.returncode != 0:
            raise AssertionError(f"--daemon-status failed: {res.stdout}\n{res.stderr}")
        return json.loads(res.stdout)


    def _daemon_stop(agni: Path, env: dict[str, str]) -> None:
        subprocess.run(
            [str(agni), "--daemon-stop"],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )


    def _write_workspace(
        root: Path,
        pkg_name: str,
        *,
        num_extra_mods: int,
        base_value: int,
        fns_per_mod: int = 1,
    ) -> Path:
        src = root / "src"
        src.mkdir(parents=True, exist_ok=True)
        manifest = root / "agni.toml"
        manifest.write_text(
            f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\n',
            encoding="utf-8",
        )

        lib_lines = ["module lib;"]
        for i in range(fns_per_mod):
            lib_lines.append(
                f"pub fn lib_fn_{i}(x: i32): i32 {{ return x + {base_value + i}; }}"
            )
        (src / "lib.agni").write_text("\n".join(lib_lines) + "\n", encoding="utf-8")

        imports = ["import lib;"]
        terms = ["lib::lib_fn_0(1)"]
        for m in range(num_extra_mods):
            mod_name = f"mod_{m}"
            mod_lines = [f"module {mod_name};"]
            for i in range(fns_per_mod):
                mod_lines.append(
                    f"pub fn {mod_name}_fn_{i}(x: i32): i32 {{ return x + {base_value + m * 3 + i}; }}"
                )
            (src / f"{mod_name}.agni").write_text(
                "\n".join(mod_lines) + "\n", encoding="utf-8"
            )
            imports.append(f"import {mod_name};")
            terms.append(f"{mod_name}::{mod_name}_fn_0(1)")

        expr = " + ".join(terms)
        main_text = (
            "module main;\n"
            + "\n".join(imports)
            + f"\nfn main(): i32 {{ return ({expr}) % 97; }}\n"
        )
        (src / "main.agni").write_text(main_text, encoding="utf-8")
        return manifest


    class DaemonBudgetLiveTests(unittest.TestCase):
        agni: Path
        work_root: Path
        case_dir: Path
        std_cache: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.agni, cls.work_root = _resolve_config()

        def setUp(self) -> None:
            self.case_dir = self.work_root / self._testMethodName
            if self.case_dir.exists():
                shutil.rmtree(self.case_dir)
            self.case_dir.mkdir(parents=True)
            self.std_cache = self.case_dir / "std-cache"
            self.std_cache.mkdir()

        def _run_cmd(
            self,
            args: list[str],
            cwd: Path,
            env: dict[str, str],
            timeout: int = 120,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(self.agni), *args],
                cwd=str(cwd),
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=timeout,
                check=False,
            )

        def _assert_matches_oracle(
            self,
            actual: subprocess.CompletedProcess[str],
            oracle: subprocess.CompletedProcess[str],
            label: str,
            *,
            strip_cache_hit: bool = False,
        ) -> None:
            self.assertEqual(
                actual.returncode,
                oracle.returncode,
                f"{label}: rc actual={actual.returncode} oracle={oracle.returncode}\n"
                f"actual={actual.stdout}\n{actual.stderr}\n"
                f"oracle={oracle.stdout}\n{oracle.stderr}",
            )
            actual_out = _normalize_stdio(actual.stdout)
            oracle_out = _normalize_stdio(oracle.stdout)
            if strip_cache_hit:
                actual_out = actual_out.replace(" (cache hit)", "")
                oracle_out = oracle_out.replace(" (cache hit)", "")
            self.assertEqual(
                actual_out,
                oracle_out,
                f"{label}: stdout mismatch",
            )
            self.assertEqual(
                _normalize_stdio(actual.stderr),
                _normalize_stdio(oracle.stderr),
                f"{label}: stderr mismatch",
            )

        def test_alternating_workspaces_identical_filenames(self) -> None:
            env = _make_daemon_env(self.std_cache, "alt")
            oracle_env = dict(env)
            oracle_env["AGNI_DAEMON"] = "off"
            try:
                ws_small = self.case_dir / "ws_small"
                ws_large = self.case_dir / "ws_large"
                m_small = _write_workspace(
                    ws_small, "ws_small", num_extra_mods=0, base_value=5
                )
                m_large = _write_workspace(
                    ws_large, "ws_large", num_extra_mods=10, base_value=11
                )

                expected_small = (1 + 5) % 97
                expected_large = ((1 + 11) + sum(1 + 11 + m * 3 for m in range(10))) % 97
                self.assertNotEqual(expected_small, expected_large)

                for step in range(2):
                    for name, ws, manifest, expected_rc in (
                        ("small", ws_small, m_small, expected_small),
                        ("large", ws_large, m_large, expected_large),
                    ):
                        r_check = self._run_cmd(
                            ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                            ws,
                            env,
                        )
                        o_check = self._run_cmd(
                            [
                                "check",
                                "--no-daemon",
                                "--no-incremental",
                                "--manifest-path",
                                str(manifest),
                                "--offline",
                            ],
                            ws,
                            oracle_env,
                        )
                        self.assertEqual(r_check.returncode, 0, r_check.stdout + r_check.stderr)
                        self._assert_matches_oracle(r_check, o_check, f"{name} check step {step}")

                        r_build = self._run_cmd(
                            [
                                "build",
                                "--daemon",
                                "--debug=none",
                                "--manifest-path",
                                str(manifest),
                                "--offline",
                            ],
                            ws,
                            env,
                        )
                        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
                        exe_path = ws / ".agni" / "build" / "dev" / f"ws_{name}{EXE_EXT}"
                        self.assertTrue(exe_path.is_file(), f"missing daemon built executable {exe_path}")
                        run_daemon_exe = subprocess.run([str(exe_path)], capture_output=True, check=False)
                        self.assertEqual(
                            run_daemon_exe.returncode,
                            expected_rc,
                            f"{name} step {step}: wrong daemon exe exit code {run_daemon_exe.returncode}",
                        )

                        o_build = self._run_cmd(
                            [
                                "build",
                                "--no-daemon",
                                "--no-incremental",
                                "--debug=none",
                                "--manifest-path",
                                str(manifest),
                                "--offline",
                            ],
                            ws,
                            oracle_env,
                        )
                        self.assertEqual(o_build.returncode, 0, o_build.stdout + o_build.stderr)
                        self._assert_matches_oracle(
                            r_build,
                            o_build,
                            f"{name} build step {step}",
                            strip_cache_hit=True,
                        )

                        self.assertTrue(exe_path.is_file(), f"missing oracle built executable {exe_path}")
                        run_oracle_exe = subprocess.run([str(exe_path)], capture_output=True, check=False)
                        self.assertEqual(
                            run_oracle_exe.returncode,
                            expected_rc,
                            f"{name} step {step}: wrong oracle exe exit code {run_oracle_exe.returncode}",
                        )
                        self.assertEqual(run_daemon_exe.stdout, run_oracle_exe.stdout)
                        self.assertEqual(run_daemon_exe.stderr, run_oracle_exe.stderr)

                status = _daemon_status(self.agni, env)
                self.assertEqual(status.get("status"), "running")
                budget = status["budget"]
                self.assertEqual(budget["pinned_count"], 0)
            finally:
                _daemon_stop(self.agni, env)

        def test_budget_profiles_and_tight_cap_trim(self) -> None:
            env = _make_daemon_env(
                self.std_cache,
                "tight",
                extra={
                    "AGNI_DAEMON_CACHE_BUDGET": "256KiB",
                    "AGNI_DAEMON_MAX_WORKERS": "1",
                },
            )
            try:
                for idx in range(5):
                    ws = self.case_dir / f"ws_cap_{idx}"
                    manifest = _write_workspace(
                        ws,
                        f"ws_cap_{idx}",
                        num_extra_mods=8,
                        base_value=idx + 1,
                        fns_per_mod=25,
                    )
                    res = self._run_cmd(
                        ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                        ws,
                        env,
                    )
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

                status = _daemon_status(self.agni, env)
                self.assertEqual(status.get("status"), "running")
                budget = status["budget"]
                self.assertEqual(budget["source"], "env_budget")
                self.assertEqual(budget["worker_target_bytes"], 256 * 1024)
                self.assertEqual(budget["pinned_count"], 0)
                self.assertLessEqual(budget["retained_bytes"], budget["worker_target_bytes"])
                self.assertTrue(
                    budget["trims"] > 0
                    or budget["evictions"] > 0
                    or budget["admit_blocked"] > 0,
                    f"expected trim/evict/admit_blocked under 256KiB cap, got budget={budget}",
                )
            finally:
                _daemon_stop(self.agni, env)

            prof_env = _make_daemon_env(
                self.std_cache,
                "profile_low",
                extra={"AGNI_DAEMON_PROFILE": "low"},
            )
            try:
                ws = self.case_dir / "ws_prof_low"
                manifest = _write_workspace(ws, "ws_prof_low", num_extra_mods=0, base_value=3)
                res = self._run_cmd(
                    ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                    ws,
                    prof_env,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                budget = _daemon_status(self.agni, prof_env)["budget"]
                self.assertEqual(budget["profile"], "low")
                self.assertTrue(budget["source"].startswith("env_profile"))
                self.assertEqual(budget["pinned_count"], 0)
            finally:
                _daemon_stop(self.agni, prof_env)

        def test_accounting_off_and_owner_disable_modes(self) -> None:
            ws = self.case_dir / "ws_modes"
            manifest = _write_workspace(ws, "ws_modes", num_extra_mods=2, base_value=7)

            acct_env = _make_daemon_env(
                self.std_cache,
                "mode_acct",
                extra={"AGNI_DAEMON_BUDGET_MODE": "accounting"},
            )
            try:
                res = self._run_cmd(
                    [
                        "check",
                        "--daemon",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--cache-dir",
                        str(self.case_dir / "cache_acct"),
                    ],
                    ws,
                    acct_env,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                status = _daemon_status(self.agni, acct_env)
                self.assertEqual(status.get("status"), "running")
                budget = status["budget"]
                self.assertEqual(budget["mode"], "accounting")
                self.assertEqual(budget["trims"], 0)
            finally:
                _daemon_stop(self.agni, acct_env)

            off_env = _make_daemon_env(
                self.std_cache,
                "mode_off",
                extra={"AGNI_DAEMON_BUDGET_MODE": "off"},
            )
            try:
                res = self._run_cmd(
                    [
                        "check",
                        "--daemon",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--cache-dir",
                        str(self.case_dir / "cache_off"),
                    ],
                    ws,
                    off_env,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                status = _daemon_status(self.agni, off_env)
                self.assertEqual(status.get("status"), "running")
                budget = status["budget"]
                self.assertEqual(budget["mode"], "off")
                self.assertEqual(budget["retained_bytes"], 0)
            finally:
                _daemon_stop(self.agni, off_env)

            dis_env = _make_daemon_env(
                self.std_cache,
                "disable_programs",
                extra={"AGNI_DAEMON_CACHE_DISABLE": "programs"},
            )
            try:
                res = self._run_cmd(
                    [
                        "check",
                        "--daemon",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--cache-dir",
                        str(self.case_dir / "cache_dis"),
                    ],
                    ws,
                    dis_env,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                status = _daemon_status(self.agni, dis_env)
                self.assertEqual(status.get("status"), "running")
                budget = status["budget"]
                self.assertEqual(budget["owners"]["programs"]["entries"], 0)
            finally:
                _daemon_stop(self.agni, dis_env)

        def test_cancellation_checkpoint_no_poison_or_pin_leak(self) -> None:
            env = _make_daemon_env(self.std_cache, "cancel")
            oracle_env = dict(env)
            oracle_env["AGNI_DAEMON"] = "off"
            try:
                ws = self.case_dir / "ws_cancel"
                manifest = _write_workspace(ws, "ws_cancel", num_extra_mods=2, base_value=9)

                prime = self._run_cmd(
                    ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                    ws,
                    env,
                )
                self.assertEqual(prime.returncode, 0, prime.stdout + prime.stderr)

                for idx, stage in enumerate(("before_publish", "after_warm"), start=1):
                    if idx > 1:
                        reprime = self._run_cmd(
                            ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                            ws,
                            env,
                        )
                        self.assertEqual(reprime.returncode, 0, reprime.stdout + reprime.stderr)
                    # Edit src/main.agni to miss CheckCache and exercise warm-pin acquisition + cancel checkpoints.
                    (ws / "src" / "main.agni").write_text(
                        "module main;\n"
                        "import lib;\n"
                        "import mod_0;\n"
                        "import mod_1;\n"
                        f"fn main(): i32 {{ return (lib::lib_fn_0(1) + mod_0::mod_0_fn_0(1) + mod_1::mod_1_fn_0(1) + {idx}) % 97; }}\n",
                        encoding="utf-8",
                    )
                    cancel_env = dict(env, AGNI_INTERNAL_DAEMON_CANCEL_STAGE=stage)
                    res = self._run_cmd(
                        ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                        ws,
                        cancel_env,
                    )
                    self.assertEqual(
                        res.returncode,
                        130,
                        f"cancel stage={stage} expected rc=130, got {res.returncode}: {res.stdout}\n{res.stderr}",
                    )
                    budget = _daemon_status(self.agni, env)["budget"]
                    self.assertGreaterEqual(budget["cancellations"], idx)
                    self.assertEqual(budget["pinned_count"], 0)

                clean = self._run_cmd(
                    ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                    ws,
                    env,
                )
                oracle = self._run_cmd(
                    [
                        "check",
                        "--no-daemon",
                        "--no-incremental",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                    ],
                    ws,
                    oracle_env,
                )
                self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
                self._assert_matches_oracle(clean, oracle, "post-cancel clean check")
                budget = _daemon_status(self.agni, env)["budget"]
                self.assertEqual(budget["pinned_count"], 0)
            finally:
                _daemon_stop(self.agni, env)

        def test_warm_eligibility_reason_histogram_and_mini_soak(self) -> None:
            env = _make_daemon_env(
                self.std_cache,
                "soak",
                extra={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"},
            )
            try:
                ws = self.case_dir / "ws_soak"
                manifest = _write_workspace(ws, "ws_soak", num_extra_mods=2, base_value=4)
                timings_dir = self.case_dir / "timings"
                timings_dir.mkdir()

                t_prime = timings_dir / "prime.json"
                r_prime = self._run_cmd(
                    [
                        "check",
                        "--daemon",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--timings",
                        str(t_prime),
                    ],
                    ws,
                    env,
                )
                self.assertEqual(r_prime.returncode, 0, r_prime.stdout + r_prime.stderr)

                t_lint = timings_dir / "lint.json"
                r_lint = self._run_cmd(
                    [
                        "check",
                        "--daemon",
                        "--lint",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--timings",
                        str(t_lint),
                    ],
                    ws,
                    env,
                )
                self.assertEqual(r_lint.returncode, 0, r_lint.stdout + r_lint.stderr)

                detail_path = t_lint.with_name(t_lint.name + ".detail.json")
                self.assertTrue(detail_path.is_file(), f"missing detail timings {detail_path}")
                detail = json.loads(detail_path.read_text(encoding="utf-8"))
                self.assertIsInstance(detail.get("daemon_budget"), dict)
                inelig = detail.get("reason_histograms", {}).get("warm_ineligible_reason", {})
                self.assertGreaterEqual(
                    int(inelig.get("lint_or_doc", 0)),
                    1,
                    f"expected lint_or_doc >= 1 in detail={detail.get('reason_histograms')}",
                )

                entry_counts: list[int] = []
                for _ in range(40):
                    r_rep = self._run_cmd(
                        ["check", "--daemon", "--manifest-path", str(manifest), "--offline"],
                        ws,
                        env,
                    )
                    self.assertEqual(r_rep.returncode, 0, r_rep.stdout + r_rep.stderr)
                    status = _daemon_status(self.agni, env)
                    entry_counts.append(int(status["cache_entries"]))
                    self.assertEqual(status["budget"]["pinned_count"], 0)

                last_20 = entry_counts[-20:]
                self.assertEqual(
                    len(set(last_20)),
                    1,
                    f"expected flat cache_entries over last 20 soak checks, got {last_20}",
                )
            finally:
                _daemon_stop(self.agni, env)


    def _pop_cli_config() -> list[str]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        args = sys.argv[1:]
        remaining: list[str] = []
        if args and not args[0].startswith("-") and Path(args[0]).is_file():
            AGNI_BIN = Path(args[0]).resolve(strict=True)
            args = args[1:]
            if args and not args[0].startswith("-"):
                WORK_ROOT = Path(args[0]).resolve()
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
                args = args[1:]
        remaining = args
        return [sys.argv[0], *remaining]

    return [("DaemonBudgetLiveTests", DaemonBudgetLiveTests)]


def _section_generics_partition() -> list[tuple[str, type[unittest.TestCase]]]:
    """P05 live generics monomorphization, partition, delta CGU keys, and body-sharing tests.

Usage:
    python -I tests/test_p05_generics_partition.py <agni_exe> [<work_dir>]
"""


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    EXE_EXT = ".exe" if os.name == "nt" else ""

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
    _TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


    def _resolve_config() -> tuple[Path, Path]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        if AGNI_BIN is not None:
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p05_generics_partition_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p05_generics_partition_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )


    def _read_timings(timings_path: Path) -> tuple[dict, dict]:
        if not timings_path.is_file():
            raise AssertionError(f"Missing timings file: {timings_path}")
        detail_path = timings_path.with_name(timings_path.name + ".detail.json")
        if not detail_path.is_file():
            raise AssertionError(f"Missing detail timings file: {detail_path}")
        summary = json.loads(timings_path.read_text(encoding="utf-8"))
        detail = json.loads(detail_path.read_text(encoding="utf-8"))
        return summary, detail


    def _generics_stats(detail: dict) -> dict:
        stats = detail.get("generics")
        if isinstance(stats, dict):
            return stats
        raise AssertionError(
            f"0.2-detail missing generics object: keys={sorted(detail.keys())} generics={stats!r}"
        )


    def _find_delta_files(cache_root: Path) -> list[Path]:
        if not cache_root.is_dir():
            return []
        return sorted(p for p in cache_root.rglob("cgu-key-delta.v1") if p.is_file())


    class GenericsPartitionLiveTests(unittest.TestCase):
        agni: Path
        work_root: Path
        case_dir: Path
        std_cache: Path
        _seq: int = 0

        @classmethod
        def setUpClass(cls) -> None:
            cls.agni, cls.work_root = _resolve_config()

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
            for key in (
                "AGNI_DAEMON",
                "CRUX_DAEMON",
                "AGNI_NO_INCREMENTAL",
                "AGNI_INTERNAL_CGU_KEY_DELTA",
                "AGNI_INTERNAL_GENERIC_BODY_SHARING",
                "AGNI_INTERNAL_VERIFY_DEMAND_GRAPH",
                "AGNI_INTERNAL_PARTITION_MEMO",
            ):
                env.pop(key, None)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = str(self.std_cache)
            env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
            if extra:
                env.update(extra)
            return env

        def _next_timings(self, tag: str) -> Path:
            self._seq += 1
            tdir = self.case_dir / "timings"
            tdir.mkdir(exist_ok=True)
            return tdir / f"{self._seq:02d}_{tag}.json"

        def _build_and_run(
            self,
            main_src: Path,
            tag: str,
            *,
            cache_dir: Path,
            out_exe: Path | None = None,
            debug: str = "none",
            jobs: int | None = None,
            no_incremental: bool = False,
            extra_env: dict[str, str] | None = None,
        ) -> tuple[dict, dict, int]:
            if out_exe is None:
                out_exe = self.case_dir / f"{self._seq + 1:02d}_{tag}{EXE_EXT}"
            timings_path = self._next_timings(tag)
            cmd = [
                str(self.agni),
                "build",
                str(main_src),
                "-o",
                str(out_exe),
                "--cache-root",
                str(cache_dir),
                "--timings",
                str(timings_path),
                "--no-daemon",
                f"--debug={debug}",
            ]
            if jobs is not None:
                cmd.extend(["-j", str(jobs)])
            if no_incremental:
                cmd.append("--no-incremental")

            proc = subprocess.run(
                cmd,
                cwd=str(main_src.parent),
                env=self._make_env(extra_env),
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
                f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            summary, detail = _read_timings(timings_path)

            run = subprocess.run(
                [str(out_exe)],
                cwd=str(main_src.parent),
                env=self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=30,
                check=False,
            )
            return summary, detail, run.returncode

        def test_duplicate_request_single_materialization_and_detail_telemetry(self) -> None:
            ws = self.case_dir / "ws"
            ws.mkdir()

            (ws / "gen.agni").write_text(
                "module gen;\n"
                "pub struct Box<T: Copy>: Copy { val: T; }\n"
                "pub fn box_add<T: Copy>(x: T, acc: i32): i32 {\n"
                "    let b = Box<T> { val: x };\n"
                "    discard b;\n"
                "    return acc + 2;\n"
                "}\n",
                encoding="utf-8",
            )

            imports = []
            terms = []
            for m in range(4):
                calls = " + ".join(f"gen::box_add<i32>({k}, x)" for k in range(5))
                (ws / f"m{m}.agni").write_text(
                    f"module m{m};\n"
                    "import gen;\n"
                    f"pub fn run_{m}(x: i32): i32 {{\n"
                    f"    return ({calls}) % 53;\n"
                    "}\n",
                    encoding="utf-8",
                )
                imports.append(f"import m{m};")
                terms.append(f"m{m}::run_{m}({m + 1})")

            main_src = ws / "main.agni"
            main_src.write_text(
                "module main;\n"
                + "\n".join(imports)
                + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
                encoding="utf-8",
            )

            inc_cache = self.case_dir / "cache_inc"
            oracle_cache = self.case_dir / "cache_oracle"
            fresh_inst_env = {"AGNI_INTERNAL_PARTITION_MEMO": "off"}
            summary, detail, exit_inc = self._build_and_run(
                main_src, "dup_inc", cache_dir=inc_cache, extra_env=fresh_inst_env
            )
            oracle_summary, _, exit_oracle = self._build_and_run(
                main_src,
                "dup_oracle",
                cache_dir=oracle_cache,
                no_incremental=True,
                extra_env=fresh_inst_env,
            )

            self.assertEqual(exit_inc, exit_oracle)
            gen = _generics_stats(detail)
            self.assertEqual(
                summary["counters"]["user_instances_created"],
                1,
                f"expected exactly 1 user generic instance for box_add<i32>, got {summary['counters']}",
            )
            self.assertEqual(
                gen["unique_identities"],
                1,
                f"expected unique_identities == 1, got {gen}",
            )
            self.assertEqual(
                summary["counters"]["instances_created"],
                oracle_summary["counters"]["instances_created"],
            )
            self.assertGreater(
                gen["same_request_dedup_hits"],
                0,
                f"expected same_request_dedup_hits > 0, got {gen}",
            )
            self.assertGreater(
                gen["substitution_cache_hits"],
                0,
                f"expected substitution_cache_hits > 0, got {gen}",
            )
            self.assertTrue(
                isinstance(gen.get("top_fan_out"), list) and len(gen["top_fan_out"]) > 0,
                f"expected non-empty top_fan_out, got {gen}",
            )

        def test_delta_cgu_keys_verify_and_invalidation(self) -> None:
            ws = self.case_dir / "ws"
            ws.mkdir()

            (ws / "gen.agni").write_text(
                "module gen;\n"
                "pub struct Wrap<T: Copy>: Copy { v: T; }\n"
                "pub fn wrap_score<T: Copy>(x: T, bias: i32): i32 {\n"
                "    let w = Wrap<T> { v: x };\n"
                "    discard w;\n"
                "    return bias + 1;\n"
                "}\n",
                encoding="utf-8",
            )

            def write_mod(idx: int, priv_val: int) -> None:
                (ws / f"m{idx}.agni").write_text(
                    f"module m{idx};\n"
                    "import gen;\n"
                    f"fn priv_helper(): i32 {{ return {priv_val}; }}\n"
                    f"pub fn step_{idx}(x: i32): i32 {{\n"
                    f"    return gen::wrap_score<i32>(x, priv_helper() + {idx + 1});\n"
                    "}\n",
                    encoding="utf-8",
                )

            imports = []
            terms = []
            for idx in range(10):
                write_mod(idx, idx + 1)
                imports.append(f"import m{idx};")
                terms.append(f"m{idx}::step_{idx}({idx})")

            main_src = ws / "main.agni"
            main_src.write_text(
                "module main;\n"
                + "\n".join(imports)
                + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
                encoding="utf-8",
            )

            cache_dir = self.case_dir / "cache"
            delta_exe = self.case_dir / f"delta_app{EXE_EXT}"
            verify_env = {"AGNI_INTERNAL_CGU_KEY_DELTA": "verify"}

            # 1. Cold build populates cgu-key-delta.v1.
            _, _, exit_cold = self._build_and_run(
                main_src,
                "delta_cold",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="none",
                extra_env=verify_env,
            )
            delta_files = _find_delta_files(cache_dir)
            self.assertTrue(delta_files, f"expected cgu-key-delta.v1 under {cache_dir}")

            # 2. Private-body edit in 1 of 10 modules under verify mode.
            write_mod(0, 17)
            s_edit, d_edit, exit_edit = self._build_and_run(
                main_src,
                "delta_edit",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="none",
                extra_env=verify_env,
            )
            self.assertNotEqual(exit_edit, exit_cold)
            g_edit = _generics_stats(d_edit)
            self.assertGreaterEqual(
                g_edit["keys_delta_reused"],
                8,
                f"expected >=8 delta-reused CGU keys on 1-module private edit, got {g_edit}",
            )
            self.assertLessEqual(
                s_edit["counters"]["partition_keys_recomputed"],
                2,
                f"expected <=2 recomputed CGU keys on 1-module private edit, got {s_edit['counters']}",
            )

            # 3. Debug-level switch (--debug=lines) invalidates delta reuse safely.
            s_dbg, d_dbg, exit_dbg = self._build_and_run(
                main_src,
                "delta_debug_lines",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="lines",
                extra_env=verify_env,
            )
            self.assertEqual(exit_dbg, exit_edit)
            g_dbg = _generics_stats(d_dbg)
            self.assertEqual(
                g_dbg["keys_delta_reused"],
                0,
                f"expected 0 reused keys after debug-level switch, got {g_dbg}",
            )
            self.assertGreaterEqual(
                s_dbg["counters"]["partition_keys_recomputed"],
                8,
                f"expected full key recompute after debug-level switch, got {s_dbg['counters']}",
            )

            # 4. Restore --debug=none, then corrupt cgu-key-delta.v1 and verify safe fallback.
            self._build_and_run(
                main_src,
                "delta_reseed",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="none",
                extra_env=verify_env,
            )
            delta_files = _find_delta_files(cache_dir)
            self.assertTrue(delta_files, "missing cgu-key-delta.v1 before corruption test")
            for df in delta_files:
                raw = bytearray(df.read_bytes())
                self.assertGreater(len(raw), 4)
                raw[len(raw) // 2] ^= 0x55
                df.write_bytes(bytes(raw))

            write_mod(0, 29)
            s_corrupt, d_corrupt, exit_corrupt = self._build_and_run(
                main_src,
                "delta_corrupt",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="none",
                extra_env=verify_env,
            )
            self.assertNotEqual(exit_corrupt, exit_edit)
            g_corrupt = _generics_stats(d_corrupt)
            self.assertEqual(
                g_corrupt["keys_delta_reused"],
                0,
                f"expected 0 reused keys on corrupt delta cache, got {g_corrupt}",
            )
            self.assertGreaterEqual(
                s_corrupt["counters"]["partition_keys_recomputed"],
                8,
                f"expected full key recompute on corrupt delta cache, got {s_corrupt['counters']}",
            )

            # 5. Rollback switch AGNI_INTERNAL_CGU_KEY_DELTA=off recomputes all keys cleanly.
            write_mod(0, 31)
            s_off, d_off, exit_off = self._build_and_run(
                main_src,
                "delta_off",
                cache_dir=cache_dir,
                out_exe=delta_exe,
                debug="none",
                extra_env={"AGNI_INTERNAL_CGU_KEY_DELTA": "off"},
            )
            self.assertNotEqual(exit_off, exit_corrupt)
            g_off = _generics_stats(d_off)
            self.assertEqual(
                g_off["keys_delta_reused"],
                0,
                f"expected 0 reused keys when AGNI_INTERNAL_CGU_KEY_DELTA=off, got {g_off}",
            )
            self.assertGreaterEqual(
                s_off["counters"]["partition_keys_recomputed"],
                8,
                f"expected full key recompute when AGNI_INTERNAL_CGU_KEY_DELTA=off, got {s_off['counters']}",
            )

        def test_new_instance_edit_and_undo_with_demand_verify(self) -> None:
            ws = self.case_dir / "ws"
            ws.mkdir()

            (ws / "gen.agni").write_text(
                "module gen;\n"
                "pub struct Box<T: Copy>: Copy { val: T; }\n"
                "pub fn box_add<T: Copy>(x: T, acc: i32): i32 {\n"
                "    let b = Box<T> { val: x };\n"
                "    discard b;\n"
                "    return acc + 3;\n"
                "}\n",
                encoding="utf-8",
            )

            main_src = ws / "main.agni"
            base_main = (
                "module main;\n"
                "import gen;\n"
                "fn main(): i32 {\n"
                "    return gen::box_add<i32>(1, 4);\n"
                "}\n"
            )
            added_main = (
                "module main;\n"
                "import gen;\n"
                "fn main(): i32 {\n"
                "    return gen::box_add<i32>(1, 4) + gen::box_add<i64>(2 as i64, 5);\n"
                "}\n"
            )

            cache_dir = self.case_dir / "cache"
            demand_exe = self.case_dir / f"demand_app{EXE_EXT}"
            verify_env = {"AGNI_INTERNAL_VERIFY_DEMAND_GRAPH": "1"}

            main_src.write_text(base_main, encoding="utf-8")
            s_base, _, exit_base = self._build_and_run(
                main_src,
                "demand_base",
                cache_dir=cache_dir,
                out_exe=demand_exe,
                extra_env=verify_env,
            )
            base_instances = s_base["counters"]["instances_created"]

            main_src.write_text(added_main, encoding="utf-8")
            s_added, _, exit_added = self._build_and_run(
                main_src,
                "demand_added",
                cache_dir=cache_dir,
                out_exe=demand_exe,
                extra_env=verify_env,
            )
            added_instances = s_added["counters"]["instances_created"]
            oracle_added, _, oracle_exit_added = self._build_and_run(
                main_src,
                "demand_added_oracle",
                cache_dir=self.case_dir / "cache_oracle_added",
                no_incremental=True,
                extra_env=verify_env,
            )

            self.assertEqual(exit_added, oracle_exit_added)
            self.assertNotEqual(exit_added, exit_base)
            self.assertEqual(added_instances, oracle_added["counters"]["instances_created"])
            self.assertGreater(added_instances, base_instances)

            main_src.write_text(base_main, encoding="utf-8")
            s_undo, _, exit_undo = self._build_and_run(
                main_src,
                "demand_undo",
                cache_dir=cache_dir,
                out_exe=demand_exe,
                extra_env=verify_env,
            )
            self.assertEqual(exit_undo, exit_base)
            self.assertEqual(s_undo["counters"]["instances_created"], base_instances)

        def test_spindle_like_systems_and_job_determinism(self) -> None:
            ws = self.case_dir / "ws"
            ws.mkdir()

            comp_defs = "\n".join(
                f"pub struct Comp{i}: Copy {{ pub v{i}: i32; }}" for i in range(5)
            )
            (ws / "ecs.agni").write_text(
                "module ecs;\n"
                f"{comp_defs}\n"
                "pub struct Slot<T: Copy>: Copy { value: T; id: i32; }\n"
                "pub fn run_sys<T: Copy>(item: T, id: i32): i32 {\n"
                "    let s = Slot<T> { value: item, id: id };\n"
                "    discard s;\n"
                "    return id + 1;\n"
                "}\n",
                encoding="utf-8",
            )

            imports = []
            terms = []
            for idx in range(10):
                comp_idx = 0 if idx < 5 else (idx - 5)
                init_expr = f"ecs::Comp{comp_idx} {{ v{comp_idx}: {idx + 1} }}"
                (ws / f"sys_{idx}.agni").write_text(
                    f"module sys_{idx};\n"
                    "import ecs;\n"
                    f"pub fn tick_{idx}(base: i32): i32 {{\n"
                    f"    return ecs::run_sys<ecs::Comp{comp_idx}>({init_expr}, base + {idx});\n"
                    "}\n",
                    encoding="utf-8",
                )
                imports.append(f"import sys_{idx};")
                terms.append(f"sys_{idx}::tick_{idx}({idx + 1})")

            main_src = ws / "main.agni"
            main_src.write_text(
                "module main;\n"
                + "\n".join(imports)
                + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 97; }}\n",
                encoding="utf-8",
            )

            s_j1, _, exit_j1 = self._build_and_run(
                main_src,
                "ecs_j1",
                cache_dir=self.case_dir / "cache_j1",
                jobs=1,
                no_incremental=True,
            )
            s_j4, _, exit_j4 = self._build_and_run(
                main_src,
                "ecs_j4",
                cache_dir=self.case_dir / "cache_j4",
                jobs=4,
                no_incremental=True,
            )

            self.assertEqual(exit_j1, exit_j4)
            self.assertEqual(
                s_j1["counters"]["instances_created"],
                s_j4["counters"]["instances_created"],
            )
            self.assertEqual(s_j1["counters"]["instances"], s_j4["counters"]["instances"])
            self.assertEqual(s_j1["counters"]["user_instances_created"], 5)

        def test_body_sharing_guarded_observe_and_negative_d15(self) -> None:
            ws = self.case_dir / "ws"
            ws.mkdir()

            main_src = ws / "main.agni"
            main_src.write_text(
                "module main;\n"
                "fn phantom_val<T>(x: i32): i32 { return x + 7; }\n"
                "fn use_val<T>(x: T): T { return x; }\n"
                "fn main(): i32 {\n"
                "    let a = phantom_val<i32>(1);\n"
                "    let b = phantom_val<u64>(2);\n"
                "    let c = use_val<i32>(3);\n"
                "    let d = use_val<u32>(4 as u32) as i32;\n"
                "    return (a + b + c + d) % 97;\n"
                "}\n",
                encoding="utf-8",
            )

            obs_env = {"AGNI_INTERNAL_GENERIC_BODY_SHARING": "observe"}
            _, d_none, exit_none = self._build_and_run(
                main_src,
                "share_none",
                cache_dir=self.case_dir / "cache_none",
                debug="none",
                no_incremental=True,
                extra_env=obs_env,
            )
            _, d_lines, exit_lines = self._build_and_run(
                main_src,
                "share_lines",
                cache_dir=self.case_dir / "cache_lines",
                debug="lines",
                no_incremental=True,
                extra_env=obs_env,
            )

            self.assertEqual(exit_none, exit_lines)
            g_none = _generics_stats(d_none)
            g_lines = _generics_stats(d_lines)
            self.assertGreaterEqual(
                g_none["body_sharing_eligible"],
                2,
                f"expected body_sharing_eligible >= 2 under debug=none, got {g_none}",
            )
            self.assertGreaterEqual(
                g_none["body_sharing_shared"],
                1,
                f"expected body_sharing_shared >= 1 under debug=none, got {g_none}",
            )
            self.assertEqual(
                g_lines["body_sharing_shared"],
                0,
                f"expected body_sharing_shared == 0 under debug=lines (Drill 15), got {g_lines}",
            )


    def _pop_cli_config() -> list[str]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        args = sys.argv[1:]
        if args and not args[0].startswith("-") and Path(args[0]).is_file():
            AGNI_BIN = Path(args[0]).resolve(strict=True)
            args = args[1:]
            if args and not args[0].startswith("-"):
                WORK_ROOT = Path(args[0]).resolve()
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
                args = args[1:]
        return [sys.argv[0], *args]

    return [("GenericsPartitionLiveTests", GenericsPartitionLiveTests)]


def _section_lowering_ir_quality() -> list[tuple[str, type[unittest.TestCase]]]:
    """P07 live lowering query index, cross-unit cost shadow, opt-report, remarks, and asm emission tests.

Usage:
    python -I tests/test_p07_lowering_ir_quality.py <agni_exe> [<work_dir>]
"""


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

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
    _TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


    def _resolve_config() -> tuple[Path, Path]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        if AGNI_BIN is not None:
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p07_lowering_ir_quality_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p07_lowering_ir_quality_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )


    def _read_timings(timings_path: Path) -> tuple[dict, dict]:
        if not timings_path.is_file():
            raise AssertionError(f"Missing timings file: {timings_path}")
        detail_path = timings_path.with_name(timings_path.name + ".detail.json")
        if not detail_path.is_file():
            raise AssertionError(f"Missing companion detail timings file: {detail_path}")
        summary = json.loads(timings_path.read_text(encoding="utf-8"))
        detail = json.loads(detail_path.read_text(encoding="utf-8"))
        if summary.get("schema_version") != "0.2":
            raise AssertionError(
                f"Expected summary schema_version == '0.2', got {summary.get('schema_version')!r}"
            )
        if "lowering_queries" in summary or "cross_unit_cost" in summary:
            raise AssertionError(
                f"Schema '0.2' summary must remain untouched: keys={sorted(summary.keys())}"
            )
        if detail.get("schema_version") != "0.2-detail":
            raise AssertionError(
                f"Expected detail schema_version == '0.2-detail', got {detail.get('schema_version')!r}"
            )
        return summary, detail


    def _read_emitted_ir(cache_dir: Path) -> str:
        ir_files = sorted(cache_dir.rglob("ir/*.ll"))
        if not ir_files:
            raise AssertionError(f"No emitted LLVM IR files found under {cache_dir}")
        chunks: list[str] = []
        for path in ir_files:
            chunks.append(f"; === {path.name} ===\n")
            chunks.append(path.read_text(encoding="utf-8", errors="replace"))
        return _normalize_ir("".join(chunks))


    def _normalize_ir(text: str) -> str:
        text = text.replace("\r\n", "\n")
        text = re.sub(r'^source_filename = ".*"$', 'source_filename = "<norm>"', text, flags=re.M)
        text = re.sub(r'^; ModuleID = ".*"$', '; ModuleID = "<norm>"', text, flags=re.M)
        return text


    def _assert_valid_asm(asm_path: Path) -> str:
        if not asm_path.is_file():
            raise AssertionError(f"Missing emitted assembly file: {asm_path}")
        text = asm_path.read_text(encoding="utf-8", errors="replace")
        if len(text.strip()) == 0:
            raise AssertionError(f"Emitted assembly file is empty: {asm_path}")
        has_marker = any(
            token in text
            for token in (".text", ".globl", ".global", ".def", ".section", "ret", "retq", "mov")
        )
        if not has_marker:
            raise AssertionError(
                f"Emitted assembly lacks recognizable target markers: {asm_path}\n{text[:400]}"
            )
        return text


    def _write_closure_multi_unit_ws(ws: Path) -> Path:
        ws.mkdir(parents=True, exist_ok=True)
        (ws / "hof.agni").write_text(
            "module hof;\n"
            "pub struct Acc: Copy { pub value: i32; }\n"
            "@codegen::inline\n"
            "pub fn apply_inline<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
            "    return f(x) + 1;\n"
            "}\n"
            "pub fn apply_chain<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
            "    var a = Acc { value: x };\n"
            "    a.value = f(a.value);\n"
            "    if (a.value < 0) {\n"
            "        a.value = -a.value;\n"
            "    }\n"
            "    let step1 = a.value + 3;\n"
            "    let step2 = step1 + f(step1);\n"
            "    let step3 = step2 + 5;\n"
            "    return step3 % 97;\n"
            "}\n"
            "pub fn helper_add(a: i32, b: i32): i32 {\n"
            "    return a +% b;\n"
            "}\n",
            encoding="utf-8",
        )
        (ws / "vec.agni").write_text(
            "module vec;\n"
            "import hof;\n"
            "pub fn dot_sum(n: i32): i32 {\n"
            "    var buf: i32[64] = [0; 64];\n"
            "    var i: usize = 0;\n"
            "    while (i < 64) {\n"
            "        buf[i] = (i as i32) +% n;\n"
            "        i = i + 1;\n"
            "    }\n"
            "    var acc: i32 = 0;\n"
            "    var j: usize = 0;\n"
            "    while (j < 64) {\n"
            "        acc = hof::helper_add(acc, buf[j] *% 3);\n"
            "        j = j + 1;\n"
            "    }\n"
            "    return acc % 97;\n"
            "}\n",
            encoding="utf-8",
        )
        (ws / "worker.agni").write_text(
            "module worker;\n"
            "import hof;\n"
            "pub fn run_closures(seed: i32): i32 {\n"
            "    let offset = seed + 4;\n"
            "    let c_inline = fn(x: i32): i32 => x +% offset;\n"
            "    let c_chain = fn(x: i32): i32 => (x +% offset) +% 2;\n"
            "    let r1 = hof::apply_inline(c_inline, seed);\n"
            "    let r2 = hof::apply_chain(c_chain, r1);\n"
            "    return (r1 +% r2) % 97;\n"
            "}\n",
            encoding="utf-8",
        )
        main_src = ws / "main.agni"
        main_src.write_text(
            "module main;\n"
            "import hof;\n"
            "import vec;\n"
            "import worker;\n"
            "fn main(): i32 {\n"
            "    let w = worker::run_closures(7);\n"
            "    let v = vec::dot_sum(w);\n"
            "    let h = hof::helper_add(w, v);\n"
            "    return h % 97;\n"
            "}\n",
            encoding="utf-8",
        )
        return main_src


    class LoweringIrQualityTests(unittest.TestCase):
        agni: Path
        work_root: Path
        case_dir: Path
        std_cache: Path
        _seq: int = 0

        @classmethod
        def setUpClass(cls) -> None:
            cls.agni, cls.work_root = _resolve_config()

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
            for key in (
                "AGNI_DAEMON",
                "CRUX_DAEMON",
                "AGNI_INTERNAL_QUERY_INDEX",
                "AGNI_INTERNAL_COST_MODEL",
                "AGNI_INTERNAL_OPT_REPORT",
                "AGNI_INTERNAL_EMIT_ASM",
                "AGNI_INTERNAL_EMIT_OPT_IR",
                "AGNI_INTERNAL_EXPLAIN_INLINING",
                "AGNI_INTERNAL_EXPLAIN_VECTORIZATION",
            ):
                env.pop(key, None)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = str(self.std_cache)
            env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
            if extra:
                env.update(extra)
            return env

        def _next_timings(self, tag: str) -> Path:
            self._seq += 1
            tdir = self.case_dir / "timings"
            tdir.mkdir(exist_ok=True)
            return tdir / f"{self._seq:02d}_{tag}.json"

        def _build_and_run(
            self,
            main_src: Path,
            tag: str,
            *,
            cache_dir: Path,
            opt_level: int = 2,
            out_exe: Path | None = None,
            emit_llvm: bool = False,
            format_json: bool = False,
            extra_args: list[str] | None = None,
            extra_env: dict[str, str] | None = None,
        ) -> tuple[subprocess.CompletedProcess[str], dict, dict, subprocess.CompletedProcess[str]]:
            if out_exe is None:
                out_exe = self.case_dir / f"{self._seq + 1:02d}_{tag}{EXE_EXT}"
            timings_path = self._next_timings(tag)
            cmd = [
                str(self.agni),
                "build",
                str(main_src),
                "-o",
                str(out_exe),
                "--cache-root",
                str(cache_dir),
                "--timings",
                str(timings_path),
                "--no-daemon",
                "--debug=none",
                f"--opt-level={opt_level}",
            ]
            if emit_llvm:
                cmd.append("--emit-llvm")
            if format_json:
                cmd.extend(["--format", "json"])
            if extra_args:
                cmd.extend(extra_args)

            build_proc = subprocess.run(
                cmd,
                cwd=str(main_src.parent),
                env=self._make_env(extra_env),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=180,
                check=False,
            )
            self.assertEqual(
                build_proc.returncode,
                0,
                f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{build_proc.stdout}\nSTDERR:\n{build_proc.stderr}",
            )
            summary, detail = _read_timings(timings_path)
            run_proc = subprocess.run(
                [str(out_exe)],
                cwd=str(main_src.parent),
                env=self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=30,
                check=False,
            )
            return build_proc, summary, detail, run_proc

        def test_query_index_verify_use_off_parity(self) -> None:
            main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")

            _, _, verify_detail, verify_run = self._build_and_run(
                main_src,
                "qi_verify",
                cache_dir=self.case_dir / "cache_verify",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_QUERY_INDEX": "verify"},
            )
            self.assertEqual(verify_detail["lowering_queries"]["mode"], "verify")

            use_cache = self.case_dir / "cache_use"
            _, _, use_detail, use_run = self._build_and_run(
                main_src,
                "qi_use",
                cache_dir=use_cache,
                opt_level=2,
                emit_llvm=True,
                extra_env={"AGNI_INTERNAL_QUERY_INDEX": "use"},
            )
            use_ir = _read_emitted_ir(use_cache)

            off_cache = self.case_dir / "cache_off"
            _, _, off_detail, off_run = self._build_and_run(
                main_src,
                "qi_off",
                cache_dir=off_cache,
                opt_level=2,
                emit_llvm=True,
                extra_env={"AGNI_INTERNAL_QUERY_INDEX": "off"},
            )
            off_ir = _read_emitted_ir(off_cache)

            self.assertEqual(use_run.returncode, off_run.returncode)
            self.assertEqual(use_run.stdout, off_run.stdout)
            self.assertEqual(use_run.returncode, verify_run.returncode)
            self.assertEqual(use_ir, off_ir, "Query index use vs off produced different normalized LLVM IR")

            lq_use = use_detail["lowering_queries"]
            self.assertEqual(lq_use["mode"], "use")
            self.assertGreater(
                lq_use["closure_ast_walks_avoided"],
                0,
                f"expected closure_ast_walks_avoided > 0, got {lq_use}",
            )
            self.assertGreater(
                lq_use["inline_ast_walks_avoided"],
                0,
                f"expected inline_ast_walks_avoided > 0, got {lq_use}",
            )
            self.assertEqual(off_detail["lowering_queries"]["mode"], "off")
            self.assertEqual(off_detail["lowering_queries"]["closure_ast_walks_avoided"], 0)

        def test_cost_model_shadow_vs_off(self) -> None:
            main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")

            _, _, shadow_detail, shadow_run = self._build_and_run(
                main_src,
                "cost_shadow",
                cache_dir=self.case_dir / "cache_shadow",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_COST_MODEL": "shadow"},
            )
            _, _, off_detail, off_run = self._build_and_run(
                main_src,
                "cost_off",
                cache_dir=self.case_dir / "cache_off",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_COST_MODEL": "off"},
            )

            self.assertEqual(shadow_run.returncode, off_run.returncode)
            self.assertEqual(shadow_run.stdout, off_run.stdout)

            cu_shadow = shadow_detail["cross_unit_cost"]
            self.assertTrue(cu_shadow["active"], f"expected cross_unit_cost.active == True, got {cu_shadow}")
            self.assertGreater(cu_shadow["evaluated"], 0, f"expected evaluated > 0, got {cu_shadow}")
            self.assertFalse(off_detail["cross_unit_cost"]["active"])

        def test_opt_report_asm_cached_o0_json_and_multicgu(self) -> None:
            main_src = _write_closure_multi_unit_ws(self.case_dir / "ws")
            shared_cache = self.case_dir / "cache_shared"
            shared_exe = self.case_dir / f"app{EXE_EXT}"

            # Baseline O2 build to warm cache and get oracle result.
            _, _, _, baseline_run = self._build_and_run(
                main_src,
                "baseline_o2",
                cache_dir=shared_cache,
                opt_level=2,
                out_exe=shared_exe,
            )

            # Cached rebuild with --optimization-report + --emit-asm must bypass cache and emit both!
            o2_report = self.case_dir / "o2_report.json"
            o2_asm = self.case_dir / "o2_out.s"
            _, _, _, o2_run = self._build_and_run(
                main_src,
                "o2_report_cached",
                cache_dir=shared_cache,
                opt_level=2,
                out_exe=shared_exe,
                extra_args=[
                    f"--optimization-report={o2_report}",
                    "--explain-inlining",
                    "--explain-vectorization",
                    f"--emit-asm={o2_asm}",
                ],
            )
            self.assertEqual(o2_run.returncode, baseline_run.returncode)
            self.assertEqual(o2_run.stdout, baseline_run.stdout)

            report_data = json.loads(o2_report.read_text(encoding="utf-8"))
            self.assertEqual(report_data.get("schema_version"), "agni-opt-report 1")
            self.assertIsInstance(report_data.get("agni_decisions"), list)
            self.assertGreater(len(report_data["agni_decisions"]), 0)
            self.assertIsInstance(report_data.get("llvm_remarks"), list)
            self.assertTrue(
                report_data.get("llvm_remarks_available"),
                f"expected llvm_remarks_available == True at O2, got {report_data}",
            )
            self.assertEqual(report_data.get("llvm_remarks_status"), "captured")
            _assert_valid_asm(o2_asm)

            # O0 build: graceful unavailable_at_o0 remarks status + valid asm.
            o0_report = self.case_dir / "o0_report.json"
            o0_asm = self.case_dir / "o0_out.s"
            _, _, _, o0_run = self._build_and_run(
                main_src,
                "o0_report",
                cache_dir=self.case_dir / "cache_o0",
                opt_level=0,
                extra_args=[
                    f"--optimization-report={o0_report}",
                    "--explain-inlining",
                    "--explain-vectorization",
                    f"--emit-asm={o0_asm}",
                ],
            )
            self.assertEqual(o0_run.returncode, baseline_run.returncode)
            o0_data = json.loads(o0_report.read_text(encoding="utf-8"))
            self.assertEqual(o0_data.get("schema_version"), "agni-opt-report 1")
            self.assertFalse(o0_data.get("llvm_remarks_available"))
            self.assertEqual(o0_data.get("llvm_remarks_status"), "unavailable_at_o0")
            _assert_valid_asm(o0_asm)

            # --format json build: stdout must remain 100% valid JSON with no remark leakage.
            json_report = self.case_dir / "json_mode_report.json"
            json_proc, _, _, _ = self._build_and_run(
                main_src,
                "json_mode",
                cache_dir=self.case_dir / "cache_json",
                opt_level=2,
                format_json=True,
                extra_args=[
                    f"--optimization-report={json_report}",
                    "--explain-inlining",
                    "--explain-vectorization",
                ],
            )
            parsed_stdout = json.loads(json_proc.stdout)
            self.assertIsInstance(parsed_stdout, dict)
            self.assertTrue(json_report.is_file())

            # Multi-CGU build: verify no asm output collision and valid report.
            multi_ws = self.case_dir / "multi_ws"
            multi_main = _write_closure_multi_unit_ws(multi_ws)
            multi_report = self.case_dir / "multi_report.json"
            multi_asm = self.case_dir / "multi_out.s"
            _, multi_summary, _, multi_run = self._build_and_run(
                multi_main,
                "multi_cgu",
                cache_dir=self.case_dir / "cache_multi",
                opt_level=2,
                extra_args=[
                    f"--optimization-report={multi_report}",
                    "--explain-inlining",
                    "--explain-vectorization",
                    f"--emit-asm={multi_asm}",
                ],
                extra_env={"AGNI_INTERNAL_COST_MODEL": "shadow"},
            )
            self.assertEqual(multi_run.returncode, baseline_run.returncode)
            multi_data = json.loads(multi_report.read_text(encoding="utf-8"))
            self.assertEqual(multi_data.get("schema_version"), "agni-opt-report 1")
            _assert_valid_asm(multi_asm)
            self.assertGreater(
                multi_summary["counters"]["cgus_built"],
                1,
                f"expected multi-CGU build (cgus_built > 1), got {multi_summary['counters']}",
            )
            asm_outputs = multi_data.get("asm_outputs", [])
            self.assertGreater(
                len(asm_outputs),
                1,
                f"expected multiple asm_outputs for multi-CGU build, got {asm_outputs}",
            )
            self.assertEqual(
                len(asm_outputs),
                len(set(asm_outputs)),
                f"multi-CGU asm_outputs contain duplicate paths: {asm_outputs}",
            )


    def main() -> int:
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-"):
            AGNI_BIN = Path(args.pop(0)).resolve()
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args.pop(0)).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(LoweringIrQualityTests)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        return 0 if result.wasSuccessful() else 1

    return [("LoweringIrQualityTests", LoweringIrQualityTests)]


def _section_safe_codegen_opt() -> list[tuple[str, type[unittest.TestCase]]]:
    """P08 safe codegen optimizations: bounds elision, guarded fast loops, NRVO,
direct-in-place assign, immutable indirect params, checked loop induction,
kill switches, and cache isolation.

Usage:
    python -I tests/test_p08_safe_codegen_opt.py <agni_exe> [<work_dir>]
"""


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

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
    _TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None

    _OPT_ENV_KEYS = (
        "AGNI_DAEMON",
        "CRUX_DAEMON",
        "AGNI_INTERNAL_OPT_BOUNDS",
        "AGNI_INTERNAL_OPT_AGGREGATE",
        "AGNI_INTERNAL_OPT_INDUCTION",
        "AGNI_INTERNAL_OPT_TRACE",
        "AGNI_INTERNAL_SINK_CHECK",
        "AGNI_INTERNAL_OPT_REPORT",
        "AGNI_INTERNAL_EMIT_ASM",
        "AGNI_INTERNAL_EMIT_OPT_IR",
        "AGNI_INTERNAL_EXPLAIN_INLINING",
        "AGNI_INTERNAL_EXPLAIN_VECTORIZATION",
    )


    def _resolve_config() -> tuple[Path, Path]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        if AGNI_BIN is not None:
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p08_safe_codegen_opt_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p08_safe_codegen_opt_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )


    def _normalize_ir(text: str) -> str:
        text = text.replace("\r\n", "\n")
        text = re.sub(
            r'^source_filename = ".*"$',
            'source_filename = "<norm>"',
            text,
            flags=re.M,
        )
        text = re.sub(
            r'^; ModuleID = ".*"$',
            '; ModuleID = "<norm>"',
            text,
            flags=re.M,
        )
        return text


    def _read_emitted_ir(cache_dir: Path) -> str:
        ir_files = sorted(cache_dir.rglob("ir/*.ll"))
        if not ir_files:
            raise AssertionError(f"No emitted LLVM IR files found under {cache_dir}")
        chunks: list[str] = []
        for path in ir_files:
            chunks.append(f"; === {path.name} ===\n")
            chunks.append(path.read_text(encoding="utf-8", errors="replace"))
        return _normalize_ir("".join(chunks))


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


    def _count_panic_calls(ir_body: str, panic_code: str | None = None) -> int:
        if panic_code is None:
            return len(re.findall(r"\bcall\b[^\n]*@agni_panic\b", ir_body))
        # Count either panic calls whose block/args mention the code or explicit code strings.
        lines = ir_body.splitlines()
        count = 0
        for idx, line in enumerate(lines):
            if "@agni_panic" not in line:
                continue
            window = "\n".join(lines[max(0, idx - 4) : idx + 1])
            if panic_code in window:
                count += 1
        return count


    def _count_allocas(ir_body: str) -> int:
        return len(re.findall(r"=\s*alloca\b", ir_body))


    def _count_memcpys(ir_body: str) -> int:
        return len(re.findall(r"\bcall\b[^\n]*@llvm\.memcpy\.", ir_body))


    def _extract_panic_loc(stderr: str, code: str) -> str | None:
        match = re.search(rf"([^\s:]+:\d+:\d+:\s*{re.escape(code)})", stderr)
        return match.group(1) if match else None


    def _has_fast_loop_without_panic(ir_body: str) -> bool:
        blocks: dict[str, str] = {}
        current_label = "entry"
        buf: list[str] = []
        for line in ir_body.splitlines()[1:]:
            if line == "}":
                break
            label_match = re.match(r"^([A-Za-z0-9_.$]+):", line)
            if label_match:
                blocks[current_label] = "\n".join(buf)
                current_label = label_match.group(1)
                buf = []
            else:
                buf.append(line)
        blocks[current_label] = "\n".join(buf)

        panic_free = {
            label for label, content in blocks.items() if "@agni_panic" not in content
        }
        all_edges: dict[str, list[str]] = {}
        edges: dict[str, list[str]] = {}
        for label, content in blocks.items():
            all_targets = [
                match.group(1)
                for match in re.finditer(r"\blabel\s+%([A-Za-z0-9_.$]+)\b", content)
            ]
            all_edges[label] = all_targets
            if label in panic_free:
                edges[label] = [t for t in all_targets if t in panic_free]

        # Tarjan SCC over panic-free blocks to detect a genuine panic-free loop cycle.
        index = 0
        indices: dict[str, int] = {}
        lowlink: dict[str, int] = {}
        stack: list[str] = []
        on_stack: set[str] = set()
        sccs: list[set[str]] = []

        def strongconnect(node: str) -> None:
            nonlocal index
            indices[node] = index
            lowlink[node] = index
            index += 1
            stack.append(node)
            on_stack.add(node)
            for nxt in edges.get(node, ()):
                if nxt not in indices:
                    strongconnect(nxt)
                    lowlink[node] = min(lowlink[node], lowlink[nxt])
                elif nxt in on_stack:
                    lowlink[node] = min(lowlink[node], indices[nxt])
            if lowlink[node] == indices[node]:
                comp: set[str] = set()
                while True:
                    member = stack.pop()
                    on_stack.remove(member)
                    comp.add(member)
                    if member == node:
                        break
                sccs.append(comp)

        for node in panic_free:
            if node not in indices:
                strongconnect(node)

        for comp in sccs:
            is_cycle = len(comp) > 1 or any(
                node in edges.get(node, ()) for node in comp
            )
            if not is_cycle:
                continue
            if any(
                target not in panic_free
                for node in comp
                for target in all_edges.get(node, ())
            ):
                continue
            combined = "\n".join(blocks[node] for node in comp)
            if "load " in combined and "store " in combined:
                return True
        return False


    def _extract_asm_function(asm_text: str, name_fragment: str) -> str:
        escaped = re.escape(name_fragment)
        label_re = re.compile(rf'^"?[^"\n]*{escaped}"?\s*:', re.M)
        match = label_re.search(asm_text)
        if not match:
            raise AssertionError(
                f"Could not locate assembly function matching {name_fragment!r}"
            )
        start = match.start()
        rest = asm_text[match.end() :]
        end_re = re.compile(
            r"^(?:\s*\.seh_endproc\b|\s*\.cfi_endproc\b|\s*\.size\b|\"?[A-Za-z_][^\s:]*\":|[A-Za-z_][A-Za-z0-9_.$]*:)",
            re.M,
        )
        end_match = end_re.search(rest)
        if end_match:
            return asm_text[start : match.end() + end_match.end()]
        return asm_text[start:]


    class SafeCodegenOptTests(unittest.TestCase):
        agni: Path
        work_root: Path
        case_dir: Path
        std_cache: Path
        _seq: int = 0

        @classmethod
        def setUpClass(cls) -> None:
            cls.agni, cls.work_root = _resolve_config()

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
            for key in _OPT_ENV_KEYS:
                env.pop(key, None)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = str(self.std_cache)
            if extra:
                env.update(extra)
            return env

        def _build_and_run(
            self,
            src: Path,
            tag: str,
            *,
            cache_dir: Path | None = None,
            opt_level: int = 2,
            emit_llvm: bool = False,
            format_json: bool = False,
            sink_check: bool = False,
            extra_args: list[str] | None = None,
            extra_env: dict[str, str] | None = None,
        ) -> tuple[subprocess.CompletedProcess[str], subprocess.CompletedProcess[str], Path]:
            self._seq += 1
            if cache_dir is None:
                cache_dir = self.case_dir / f"cache_{self._seq:02d}_{tag}"
            out_exe = self.case_dir / f"{self._seq:02d}_{tag}{EXE_EXT}"
            cmd = [
                str(self.agni),
                "build",
                str(src),
                "-o",
                str(out_exe),
                "--cache-root",
                str(cache_dir),
                "--no-daemon",
                "--debug=none",
                f"--opt-level={opt_level}",
            ]
            if emit_llvm:
                cmd.append("--emit-llvm")
            if format_json:
                cmd.extend(["--format", "json"])
            if extra_args:
                cmd.extend(extra_args)

            env_overrides: dict[str, str] = {}
            if sink_check:
                env_overrides["AGNI_INTERNAL_SINK_CHECK"] = "1"
            if extra_env:
                env_overrides.update(extra_env)

            build_proc = subprocess.run(
                cmd,
                cwd=str(src.parent),
                env=self._make_env(env_overrides),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=180,
                check=False,
            )
            self.assertEqual(
                build_proc.returncode,
                0,
                f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{build_proc.stdout}\nSTDERR:\n{build_proc.stderr}",
            )
            run_proc = subprocess.run(
                [str(out_exe)],
                cwd=str(src.parent),
                env=self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=30,
                check=False,
            )
            return build_proc, run_proc, cache_dir

        def _write_src(self, filename: str, content: str) -> Path:
            path = self.case_dir / filename
            path.write_text(content, encoding="utf-8")
            return path

        def test_01_bounds_elision_guarded_loop_and_vectorization(self) -> None:
            src = self._write_src(
                "bounds_pos.agni",
                """module main;
import std::io;

@codegen::noinline
fn sum_slice(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        sum = sum +% a[i];
    }
    return sum;
}

@codegen::noinline
fn add_slices(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

@codegen::noinline
fn run_case(a: Slice<i32>, b: Slice<i32>, dst: SliceMut<i32>, n: usize): i32 {
    add_slices(dst, a, b);
    let s1 = sum_slice(a);
    let s2 = sum_slice(&*dst);
    return ((n as i32) *% 17) +% s1 +% s2;
}

fn main(): i32 {
    var a: i32[64] = [0; 64];
    var b: i32[64] = [0; 64];
    var dst: i32[64] = [0; 64];
    for (var i: usize = 0; i < 64; i += 1) {
        a[i] = (i as i32) *% 3 +% 1;
        b[i] = (i as i32) *% 5 -% 2;
    }
    let sizes: usize[12] = [0, 1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 64];
    var acc: i32 = 0;
    for (var k: usize = 0; k < sizes.len(); k += 1) {
        let n = sizes[k];
        acc = acc +% run_case(a[0..n], b[0..n], &mut dst[0..n], n);
    }
    // Unaligned subslice &a[1..18] (length 17 starting at offset 1).
    acc = acc +% run_case(&a[1..18], &b[1..18], &mut dst[1..18], 17);
    discard io::println($"{acc}");
    return 0;
}
""",
            )

            _, o0_run, _ = self._build_and_run(src, "o0_oracle", opt_level=0)
            self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

            _, on_run, on_cache = self._build_and_run(
                src,
                "bounds_on_ir",
                opt_level=2,
                emit_llvm=True,
                sink_check=True,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
            )
            self.assertEqual(on_run.returncode, 0, on_run.stderr)
            self.assertEqual(on_run.stdout, o0_run.stdout)

            _, off_run, off_cache = self._build_and_run(
                src,
                "bounds_off_ir",
                opt_level=2,
                emit_llvm=True,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
            )
            self.assertEqual(off_run.returncode, 0, off_run.stderr)
            self.assertEqual(off_run.stdout, o0_run.stdout)

            on_ir = _read_emitted_ir(on_cache)
            off_ir = _read_emitted_ir(off_cache)

            _, on_sum_body = _extract_ir_function(on_ir, "sum_slice")
            _, off_sum_body = _extract_ir_function(off_ir, "sum_slice")
            on_sum_panics = _count_panic_calls(on_sum_body)
            off_sum_panics = _count_panic_calls(off_sum_body)
            self.assertLess(
                on_sum_panics,
                off_sum_panics,
                f"expected fewer agni_panic calls in sum_slice with OPT_BOUNDS=on "
                f"({on_sum_panics} vs {off_sum_panics})",
            )

            _, on_add_body = _extract_ir_function(on_ir, "add_slices")
            _, off_add_body = _extract_ir_function(off_ir, "add_slices")
            self.assertTrue(
                _has_fast_loop_without_panic(on_add_body),
                f"expected panic-free guarded fast loop in add_slices with OPT_BOUNDS=on:\n{on_add_body}",
            )
            self.assertGreater(
                _count_panic_calls(off_add_body),
                0,
                "expected bounds-check agni_panic calls in add_slices with OPT_BOUNDS=off",
            )

            # Verify real vectorization evidence via --optimization-report and --emit-asm.
            opt_report = self.case_dir / "vec_report.json"
            opt_asm = self.case_dir / "vec_out.s"
            _, report_run, _ = self._build_and_run(
                src,
                "bounds_on_vec",
                opt_level=2,
                format_json=True,
                extra_args=[
                    f"--optimization-report={opt_report}",
                    "--explain-vectorization",
                    f"--emit-asm={opt_asm}",
                ],
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
            )
            self.assertEqual(report_run.returncode, 0, report_run.stderr)
            self.assertEqual(report_run.stdout, o0_run.stdout)

            report_data = json.loads(opt_report.read_text(encoding="utf-8"))
            remarks = report_data.get("llvm_remarks", [])
            vec_remarks = [
                r
                for r in remarks
                if "vector" in json.dumps(r).lower()
                and "add_slices" in json.dumps(r).lower()
            ]
            asm_text = opt_asm.read_text(encoding="utf-8", errors="replace")
            add_slices_asm = _extract_asm_function(asm_text, "add_slices")
            has_vec_asm = bool(
                (re.search(r"\b(vpaddd|paddd)\b", add_slices_asm)
                 and re.search(r"%?(xmm|ymm|zmm)\d+", add_slices_asm))
                or re.search(r"\badd\s+v\d+\.(?:4s|2d)\b", add_slices_asm)
            )
            self.assertTrue(
                bool(vec_remarks) or has_vec_asm,
                f"expected vectorization remark or SIMD add asm in add_slices.\n"
                f"vec_remarks={vec_remarks}\nadd_slices_asm=\n{add_slices_asm[:1600]}",
            )

        def test_02_adversarial_short_secondary_slice_and_mutated_index(self) -> None:
            short_src = self._write_src(
                "short_secondary.agni",
                """module main;
import std::io;

@codegen::noinline
fn add_short_pure(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

@codegen::noinline
fn add_short_traced(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
        discard io::eprint($"{i}:{dst[i]}\\n");
    }
}

fn main(): i32 {
    var a: i32[10] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
    var b: i32[3] = [100, 200, 300];
    var dst: i32[10] = [0; 10];
    add_short_traced(&mut dst[..], &a[..], &b[..]);
    add_short_pure(&mut dst[..], &a[..], &b[..]);
    return 0;
}
""",
            )

            _, on_traced, _ = self._build_and_run(
                short_src,
                "short_traced_on",
                opt_level=2,
                sink_check=True,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
            )
            _, off_traced, _ = self._build_and_run(
                short_src,
                "short_traced_off",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
            )
            self.assertNotEqual(on_traced.returncode, 0, "short secondary slice must panic")
            self.assertNotEqual(off_traced.returncode, 0, "baseline short slice must panic")
            self.assertIn("0:101\n1:202\n2:303\n", on_traced.stderr)
            self.assertIn("0:101\n1:202\n2:303\n", off_traced.stderr)
            self.assertEqual(
                _extract_panic_loc(on_traced.stderr, "P0006"),
                _extract_panic_loc(off_traced.stderr, "P0006"),
                f"panic location mismatch:\nON:\n{on_traced.stderr}\nOFF:\n{off_traced.stderr}",
            )
            self.assertIsNotNone(_extract_panic_loc(on_traced.stderr, "P0006"))

            # Pure no-call loop hitting the guarded slow fallback path directly.
            pure_src = self._write_src(
                "short_pure.agni",
                """module main;

@codegen::noinline
fn add_short_pure(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

fn main(): i32 {
    var a: i32[10] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
    var b: i32[3] = [100, 200, 300];
    var dst: i32[10] = [0; 10];
    add_short_pure(&mut dst[..], &a[..], &b[..]);
    return 0;
}
""",
            )
            _, on_pure, _ = self._build_and_run(
                pure_src,
                "short_pure_on",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
            )
            _, off_pure, _ = self._build_and_run(
                pure_src,
                "short_pure_off",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
            )
            self.assertNotEqual(on_pure.returncode, 0, "pure short secondary slice must panic")
            self.assertEqual(
                _extract_panic_loc(on_pure.stderr, "P0006"),
                _extract_panic_loc(off_pure.stderr, "P0006"),
            )
            self.assertIsNotNone(_extract_panic_loc(on_pure.stderr, "P0006"))

            # Mutated loop index inside body must retain bounds check and panic cleanly.
            mut_idx_src = self._write_src(
                "mutated_index.agni",
                """module main;

@codegen::noinline
fn mutated_sum(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        i += 2;
        sum = sum +% a[i];
    }
    return sum;
}

fn main(): i32 {
    let a: i32[5] = [1, 2, 3, 4, 5];
    return mutated_sum(&a[..]);
}
""",
            )
            _, on_mut, _ = self._build_and_run(
                mut_idx_src,
                "mut_idx_on",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
            )
            _, off_mut, _ = self._build_and_run(
                mut_idx_src,
                "mut_idx_off",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
            )
            self.assertNotEqual(on_mut.returncode, 0, "mutated index OOB must panic")
            self.assertEqual(
                _extract_panic_loc(on_mut.stderr, "P0006"),
                _extract_panic_loc(off_mut.stderr, "P0006"),
            )
            self.assertIsNotNone(_extract_panic_loc(on_mut.stderr, "P0006"))

        def test_03_nrvo_direct_assign_and_immutable_indirect_params(self) -> None:
            table_vals = ", ".join(str(k) for k in range(64))
            src = self._write_src(
                "aggregate_pos.agni",
                f"""module main;
    import std::io;

    struct State {{
        x: u32;
        count: u64;
        a: u64;
        b: u64;
    }}

    @codegen::noinline
    fn step_state(s: State): State {{
        var t: State = s;
        t.x ^= t.x << 13;
        t.x ^= t.x >> 17;
        t.x ^= t.x << 5;
        t.count += 1;
        return t;
    }}

    @codegen::noinline
    fn make_state(x: u32): State {{
        return State {{ x: x, count: 1, a: 2, b: 3 }};
    }}

    @codegen::noinline
    fn lookup_step(table: u8[64], x: u32): u32 {{
        var y: u32 = x;
        y ^= y << 13;
        y ^= y >> 17;
        y ^= y << 5;
        return y ^ (table[(x & 63) as usize] as u32);
    }}

    @codegen::noinline
    fn array_param_kernel(n: u32): u32 {{
        let table: u8[64] = [{table_vals}];
        var x: u32 = 0x12345678;
        for (var i: u32 = 0; i < n; i += 1) {{
            x = lookup_step(table, x);
        }}
        return x;
    }}

    @codegen::noinline
    fn assign_kernel(n: u32): u32 {{
        var s: State = State {{ x: 0x12345678, count: 0, a: 1, b: 2 }};
        for (var i: u32 = 0; i < n; i += 1) {{
            let next_x: u32 = s.x +% i +% 1;
            s = make_state(next_x);
        }}
        return s.x;
    }}

    @codegen::noinline
    fn step_kernel(n: u32): u32 {{
        var s: State = State {{ x: 0x12345678, count: 0, a: 1, b: 2 }};
        for (var i: u32 = 0; i < n; i += 1) {{
            s = step_state(s);
        }}
        return s.x +% (s.count as u32);
    }}

    fn main(): i32 {{
        let r1 = step_kernel(32);
        let r2 = array_param_kernel(32);
        let r3 = assign_kernel(32);
        discard io::println($"{{r1}} {{r2}} {{r3}}");
        return 0;
    }}
    """,
            )

            _, o0_run, _ = self._build_and_run(src, "agg_o0", opt_level=0)
            self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

            _, on_run, on_cache = self._build_and_run(
                src,
                "agg_on",
                opt_level=2,
                emit_llvm=True,
                sink_check=True,
                extra_env={"AGNI_INTERNAL_OPT_AGGREGATE": "on"},
            )
            self.assertEqual(on_run.returncode, 0, on_run.stderr)
            self.assertEqual(on_run.stdout, o0_run.stdout)

            _, off_run, off_cache = self._build_and_run(
                src,
                "agg_off",
                opt_level=2,
                emit_llvm=True,
                extra_env={"AGNI_INTERNAL_OPT_AGGREGATE": "off"},
            )
            self.assertEqual(off_run.returncode, 0, off_run.stderr)
            self.assertEqual(off_run.stdout, o0_run.stdout)

            on_ir = _read_emitted_ir(on_cache)
            off_ir = _read_emitted_ir(off_cache)

            on_step_hdr, on_step_body = _extract_ir_function(on_ir, "step_state")
            _, off_step_body = _extract_ir_function(off_ir, "step_state")
            self.assertIn("sret(", on_step_hdr)
            self.assertLess(
                _count_allocas(on_step_body),
                _count_allocas(off_step_body),
                f"expected NRVO to eliminate %t stack alloca in step "
                f"({_count_allocas(on_step_body)} vs {_count_allocas(off_step_body)})",
            )

            on_lookup_hdr, _ = _extract_ir_function(on_ir, "lookup_step")
            for attr in ("noalias", "readonly", "captures(none)"):
                self.assertIn(
                    attr,
                    on_lookup_hdr,
                    f"expected {attr!r} on immutable indirect param of lookup_step: {on_lookup_hdr}",
                )

            _, on_arr_body = _extract_ir_function(on_ir, "array_param_kernel")
            _, off_arr_body = _extract_ir_function(off_ir, "array_param_kernel")
            self.assertLess(
                _count_allocas(on_arr_body) + _count_memcpys(on_arr_body),
                _count_allocas(off_arr_body) + _count_memcpys(off_arr_body),
                f"expected zero-copy immutable indirect arg to cut allocas/memcpys in array_param_kernel:\n"
                f"ON: allocas={_count_allocas(on_arr_body)} memcpys={_count_memcpys(on_arr_body)}\n"
                f"OFF: allocas={_count_allocas(off_arr_body)} memcpys={_count_memcpys(off_arr_body)}",
            )

            _, on_assign_body = _extract_ir_function(on_ir, "assign_kernel")
            _, off_assign_body = _extract_ir_function(off_ir, "assign_kernel")
            self.assertLess(
                _count_allocas(on_assign_body) + _count_memcpys(on_assign_body),
                _count_allocas(off_assign_body) + _count_memcpys(off_assign_body),
                f"expected direct-in-place assign to cut allocas/memcpys in assign_kernel:\n"
                f"ON: allocas={_count_allocas(on_assign_body)} memcpys={_count_memcpys(on_assign_body)}\n"
                f"OFF: allocas={_count_allocas(off_assign_body)} memcpys={_count_memcpys(off_assign_body)}",
            )

        def test_04_adversarial_aliasing_early_return_and_float_specials(self) -> None:
            src = self._write_src(
                "aggregate_neg.agni",
                """module main;
import std::io;
import std::memory;

struct Pair {
    a: u64;
    b: u64;
    c: u64;
    d: u64;
}

struct State {
    x: u32;
    count: u64;
    a: u64;
    b: u64;
}

@codegen::noinline
fn step_early(s: State, flag: bool): State {
    var t: State = s;
    t.x ^= t.x << 13;
    if (flag) {
        return State { x: 99, count: 7, a: 3, b: 4 };
    }
    t.count += 1;
    return t;
}

@codegen::noinline
fn swap_pair(): u64 {
    var p: Pair = Pair { a: 11, b: 22, c: 33, d: 44 };
    p = Pair { a: p.b, b: p.a, c: p.d, d: p.c };
    return p.a *% 1000000 +% p.b *% 10000 +% p.c *% 100 +% p.d;
}

@codegen::noinline
fn float_specials(): u64 {
    let f32_vals: f32[5] = [0.0 / 0.0, 0.0, -0.0, 1.0 / 0.0, -1.0 / 0.0];
    let f64_vals: f64[5] = [0.0 / 0.0, 0.0, -0.0, 1.0 / 0.0, -1.0 / 0.0];
    var h: u64 = 0;
    let nz32: f32 = -0.0;
    let nz64: f64 = -0.0;
    for (var i: usize = 0; i < f32_vals.len(); i += 1) {
        let v32 = f32_vals[i] + nz32;
        let b32 = memory::bitcast<u32>(v32) as u64;
        h = (h *% 1315423911) ^ b32;
    }
    for (var j: usize = 0; j < f64_vals.len(); j += 1) {
        let v64 = f64_vals[j] + nz64;
        let b64 = memory::bitcast<u64>(v64);
        h = (h *% 1315423911) ^ b64;
    }
    return h;
}

fn main(): i32 {
    let s0 = State { x: 0x12345678, count: 0, a: 1, b: 2 };
    let e_true = step_early(s0, true);
    let e_false = step_early(s0, false);
    let sw = swap_pair();
    let fl = float_specials();
    discard io::println($"{e_true.x} {e_true.count} {e_false.x} {e_false.count} {sw} {fl}");
    return 0;
}
""",
            )

            _, o0_run, _ = self._build_and_run(src, "neg_o0", opt_level=0)
            self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

            _, on_run, on_cache = self._build_and_run(
                src,
                "neg_on",
                opt_level=2,
                emit_llvm=True,
                sink_check=True,
                extra_env={
                    "AGNI_INTERNAL_OPT_BOUNDS": "on",
                    "AGNI_INTERNAL_OPT_AGGREGATE": "on",
                },
            )
            self.assertEqual(on_run.returncode, 0, on_run.stderr)
            self.assertEqual(on_run.stdout, o0_run.stdout)

            _, off_run, off_cache = self._build_and_run(
                src,
                "neg_off",
                opt_level=2,
                emit_llvm=True,
                extra_env={
                    "AGNI_INTERNAL_OPT_BOUNDS": "off",
                    "AGNI_INTERNAL_OPT_AGGREGATE": "off",
                },
            )
            self.assertEqual(off_run.returncode, 0, off_run.stderr)
            self.assertEqual(off_run.stdout, o0_run.stdout)

            # Ensure swap_pair produced exact non-clobbered values.
            self.assertIn(" 22114433 ", on_run.stdout)

            # Ensure unsound NRVO did NOT fire on step_early (early return of different State).
            on_ir = _read_emitted_ir(on_cache)
            off_ir = _read_emitted_ir(off_cache)
            _, on_early = _extract_ir_function(on_ir, "step_early")
            _, off_early = _extract_ir_function(off_ir, "step_early")
            self.assertEqual(
                _count_allocas(on_early),
                _count_allocas(off_early),
                f"step_early must NOT apply NRVO ({_count_allocas(on_early)} vs {_count_allocas(off_early)})",
            )

        def test_05_checked_loop_induction_positive_and_negative(self) -> None:
            pos_src = self._write_src(
                "ind_pos.agni",
                """module main;
import std::io;

@codegen::noinline
fn sum_u32(n: u32): u32 {
    var acc: u32 = 0;
    for (var i: u32 = 0; i < n; i += 1) {
        acc = acc +% i;
    }
    return acc;
}

fn main(): i32 {
    discard io::println($"{sum_u32(100)}");
    return 0;
}
""",
            )

            _, o0_run, _ = self._build_and_run(pos_src, "ind_o0", opt_level=0)
            _, on_run, on_cache = self._build_and_run(
                pos_src,
                "ind_on",
                opt_level=2,
                emit_llvm=True,
                sink_check=True,
                extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "on"},
            )
            _, off_run, off_cache = self._build_and_run(
                pos_src,
                "ind_off",
                opt_level=2,
                emit_llvm=True,
                extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "off"},
            )
            self.assertEqual(on_run.returncode, 0, on_run.stderr)
            self.assertEqual(on_run.stdout, o0_run.stdout)
            self.assertEqual(off_run.stdout, o0_run.stdout)

            on_ir = _read_emitted_ir(on_cache)
            off_ir = _read_emitted_ir(off_cache)
            _, on_body = _extract_ir_function(on_ir, "sum_u32")
            _, off_body = _extract_ir_function(off_ir, "sum_u32")
            self.assertLess(
                _count_panic_calls(on_body),
                _count_panic_calls(off_body),
                f"expected fewer P0001 agni_panic calls in sum_u32 with OPT_INDUCTION=on "
                f"({_count_panic_calls(on_body)} vs {_count_panic_calls(off_body)})",
            )

            # Negative test: `<= 255` on u8 MUST still panic with P0001.
            neg_src = self._write_src(
                "ind_neg_le.agni",
                """module main;

@codegen::noinline
fn loop_u8_le(): u32 {
    var acc: u32 = 0;
    for (var i: u8 = 0; i <= 255; i += 1) {
        acc = acc +% (i as u32);
    }
    return acc;
}

fn main(): i32 {
    return loop_u8_le() as i32;
}
""",
            )
            _, neg_on, _ = self._build_and_run(
                neg_src,
                "ind_neg_on",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "on"},
            )
            _, neg_off, _ = self._build_and_run(
                neg_src,
                "ind_neg_off",
                opt_level=2,
                extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "off"},
            )
            self.assertNotEqual(neg_on.returncode, 0, "u8 <= 255 loop must overflow panic")
            self.assertNotEqual(neg_off.returncode, 0, "baseline u8 <= 255 loop must panic")
            self.assertEqual(
                _extract_panic_loc(neg_on.stderr, "P0001"),
                _extract_panic_loc(neg_off.stderr, "P0001"),
            )
            self.assertIsNotNone(_extract_panic_loc(neg_on.stderr, "P0001"))

        def test_06_kill_switches_and_cache_isolation(self) -> None:
            src = self._write_src(
                "cache_iso.agni",
                """module main;

struct State {
    x: u32;
    count: u64;
    a: u64;
    b: u64;
}

@codegen::noinline
fn sum_slice(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        sum = sum +% a[i];
    }
    return sum;
}

@codegen::noinline
fn step(s: State): State {
    var t: State = s;
    t.x ^= t.x << 13;
    t.count += 1;
    return t;
}

@codegen::noinline
fn sum_u32(n: u32): u32 {
    var acc: u32 = 0;
    for (var i: u32 = 0; i < n; i += 1) {
        acc = acc +% i;
    }
    return acc;
}

fn main(): i32 {
    let a: i32[8] = [1, 2, 3, 4, 5, 6, 7, 8];
    let s = step(State { x: 7, count: 0, a: 1, b: 2 });
    return (sum_slice(&a[..]) +% (s.x as i32) +% (sum_u32(10) as i32)) & 0x7f;
}
""",
            )
            switch_specs = (
                ("AGNI_INTERNAL_OPT_BOUNDS", "sum_slice", ("step", "sum_u32")),
                ("AGNI_INTERNAL_OPT_AGGREGATE", "step", ("sum_slice", "sum_u32")),
                ("AGNI_INTERNAL_OPT_INDUCTION", "sum_u32", ("step",)),
            )
            all_switches = tuple(spec[0] for spec in switch_specs)
            for switch, target_fn, unchanged_fns in switch_specs:
                with self.subTest(switch=switch):
                    shared_cache = self.case_dir / f"shared_{switch.lower()}"
                    env_on = {k: "off" for k in all_switches}
                    env_on[switch] = "on"
                    env_off = {k: "off" for k in all_switches}

                    _, on_run, _ = self._build_and_run(
                        src,
                        f"{switch}_on",
                        cache_dir=shared_cache,
                        opt_level=2,
                        emit_llvm=True,
                        extra_env=env_on,
                    )
                    ir_on = _read_emitted_ir(shared_cache)

                    # Clear only emitted .ll snapshots (keep object/manifest cache intact)
                    # so ir_off reflects strictly the second build and catches stale cache hits.
                    for ll_file in list(shared_cache.rglob("ir/*.ll")):
                        ll_file.unlink()

                    _, off_run, _ = self._build_and_run(
                        src,
                        f"{switch}_off",
                        cache_dir=shared_cache,
                        opt_level=2,
                        emit_llvm=True,
                        extra_env=env_off,
                    )
                    ir_off = _read_emitted_ir(shared_cache)

                    self.assertEqual(on_run.returncode, off_run.returncode)
                    _, on_target = _extract_ir_function(ir_on, target_fn)
                    _, off_target = _extract_ir_function(ir_off, target_fn)
                    self.assertNotEqual(
                        on_target,
                        off_target,
                        f"expected {switch} to change {target_fn} IR (or stale cache hit)",
                    )
                    for other_fn in unchanged_fns:
                        _, on_other = _extract_ir_function(ir_on, other_fn)
                        _, off_other = _extract_ir_function(ir_off, other_fn)
                        self.assertEqual(
                            on_other,
                            off_other,
                            f"toggling {switch} unexpectedly changed unrelated function {other_fn}",
                        )


    def main() -> int:
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-"):
            AGNI_BIN = Path(args.pop(0)).resolve()
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args.pop(0)).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(SafeCodegenOptTests)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        return 0 if result.wasSuccessful() else 1

    return [("SafeCodegenOptTests", SafeCodegenOptTests)]


def _section_pgo_and_lto() -> list[tuple[str, type[unittest.TestCase]]]:
    """P09 end-to-end PGO round-trip, cache isolation (D19), validation,
project-mode parity, and full LTO alias/parity tests.

Usage:
    python -I tests/test_p09_pgo_and_lto.py <agni_exe> [<work_dir>]
"""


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

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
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
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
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
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-"):
            AGNI_BIN = Path(args.pop(0)).resolve()
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args.pop(0)).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(PgoAndLtoTests)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        return 0 if result.wasSuccessful() else 1

    return [("PgoAndLtoTests", PgoAndLtoTests)]


def _section_parallel_scalability() -> list[tuple[str, type[unittest.TestCase]]]:
    """P10 parallel scalability, determinism across job counts and kill switches,
0.2-detail scheduler trace verification, tight transient memory budget
anti-deadlock test, and concurrent multi-project builds.

Usage:
    python -I tests/test_p10_parallel_scalability.py <agni_exe> [<work_dir>]
"""


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    EXE_EXT = ".exe" if os.name == "nt" else ""

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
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
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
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
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-"):
            AGNI_BIN = Path(args.pop(0)).resolve()
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args.pop(0)).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(ParallelScalabilityTests)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        return 0 if result.wasSuccessful() else 1

    return [("ParallelScalabilityTests", ParallelScalabilityTests)]


def _section_rollout_qualification() -> list[tuple[str, type[unittest.TestCase]]]:
    """P11 Integrated Rollout, Pairwise Combinations & Downgrade/Re-Upgrade Qualification Suite.

Usage:
    python -I tests/test_p11_rollout_qualification.py <agni_exe> [<work_dir>]
    AGNI_BIN=/path/to/agni python -I tests/test_p11_rollout_qualification.py

Optional baseline binary for test_07_downgrade_and_reupgrade_cache_compat:
    AGNI_BASELINE_BIN env var or <repo>/build-p00-baseline/agni(.exe).
    Only test_07 skips when neither exists.
"""


    import json
    import os
    from pathlib import Path
    import random
    import shutil
    import subprocess
    import sys
    import tempfile
    import time
    import unittest

    REPO_ROOT = _AGNI_REPO_ROOT
    EXE_EXT = ".exe" if os.name == "nt" else ""

    AGNI_BIN: Path = get_compiler()
    WORK_ROOT: Path = get_work_dir()
    _TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None

    _CLEAN_ENV_KEYS = (
        "AGNI_DAEMON",
        "CRUX_DAEMON",
        "AGNI_DAEMON_ID",
        "AGNI_DAEMON_IDLE_SECS",
        "AGNI_DAEMON_PROFILE",
        "AGNI_DAEMON_CACHE_BUDGET",
        "AGNI_DAEMON_BUDGET_MODE",
        "AGNI_DAEMON_CACHE_DISABLE",
        "AGNI_DAEMON_MAX_WORKERS",
        "AGNI_NO_INCREMENTAL",
        "AGNI_INTERNAL_CHECK_CACHE",
        "AGNI_INTERNAL_CHECK_CACHE_CHECKED",
        "AGNI_INTERNAL_FN_REUSE",
        "AGNI_INTERNAL_PARTITION_MEMO",
        "AGNI_INTERNAL_COOP_ADMISSION",
        "AGNI_INTERNAL_MICRO_BATCH",
        "AGNI_INTERNAL_SCHED_TRACE",
        "AGNI_INTERNAL_TRANSIENT_MEM_MIB",
        "AGNI_INTERNAL_TIMINGS_DETAIL",
        "AGNI_INTERNAL_DAEMON_CANCEL_STAGE",
        "AGNI_PKG_SNAPSHOT",
        "AGNI_STD_SNAPSHOT",
        "LLVM_PROFILE_FILE",
    )


    def _resolve_config() -> tuple[Path, Path]:
        nonlocal AGNI_BIN, WORK_ROOT, _TEMP_DIR
        if AGNI_BIN is not None:
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p11_rollout_qual_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p11_rollout_qual_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )


    def _resolve_baseline_bin() -> Path | None:
        env_base = os.environ.get("AGNI_BASELINE_BIN")
        if env_base:
            p = Path(env_base)
            if p.is_file():
                return p.resolve()
            return None
        default_base = REPO_ROOT / "build-p00-baseline" / f"agni{EXE_EXT}"
        if default_base.is_file():
            return default_base.resolve()
        return None


    def _resolve_llvm_profdata() -> Path | None:
        candidates: list[str] = []
        env_tool = os.environ.get("AGNI_LLVM_PROFDATA")
        if env_tool:
            candidates.append(env_tool)
        candidates.extend(
            [
                r"C:\Program Files\LLVM\bin\llvm-profdata.exe",
                "/usr/lib/llvm-23/bin/llvm-profdata",
            ]
        )
        which_tool = shutil.which("llvm-profdata")
        if which_tool:
            candidates.append(which_tool)
        for raw in candidates:
            path = Path(raw)
            if path.is_file():
                return path.resolve()
        return None


    def _normalize_stdio(text: str) -> str:
        return text.replace("\r\n", "\n")


    def _read_timings(timings_path: Path) -> tuple[dict, dict]:
        if not timings_path.is_file():
            raise AssertionError(f"Missing timings file: {timings_path}")
        summary = json.loads(timings_path.read_text(encoding="utf-8"))
        detail_path = timings_path.with_name(timings_path.name + ".detail.json")
        detail = (
            json.loads(detail_path.read_text(encoding="utf-8"))
            if detail_path.is_file()
            else {}
        )
        return summary, detail


    def _daemon_stop(agni: Path, env: dict[str, str]) -> None:
        subprocess.run(
            [str(agni), "--daemon-stop"],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )


    def _write_manifest(
        root: Path,
        name: str,
        deps: dict[str, str] | None = None,
        *,
        entry: str | None = "src/main.agni",
    ) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        lines = [
            "[package]",
            f'name = "{name}"',
            'version = "0.1.0"',
        ]
        if entry is not None:
            lines.append(f'entry = "{entry}"')
        if deps:
            lines.append("")
            lines.append("[dependencies]")
            for dep_name, rel_path in deps.items():
                lines.append(f'{dep_name} = {{ path = "{rel_path}" }}')
        manifest = root / "agni.toml"
        manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return manifest


    def _project_exe(proj_dir: Path, name: str, *, release: bool) -> Path:
        if release:
            return proj_dir / ".agni" / "build" / "release" / f"{name}{EXE_EXT}"
        dev_path = proj_dir / ".agni" / "build" / "dev" / f"{name}{EXE_EXT}"
        debug_path = proj_dir / ".agni" / "build" / "debug" / f"{name}{EXE_EXT}"
        if dev_path.is_file() or not debug_path.is_file():
            return dev_path
        return debug_path


    def _daemon_status(agni: Path, env: dict[str, str]) -> dict:
        res = subprocess.run(
            [str(agni), "--daemon-status", "--json"],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )
        if res.returncode != 0:
            raise AssertionError(f"--daemon-status failed: {res.stdout}\n{res.stderr}")
        return json.loads(res.stdout)


    def _norm_diag_value(val: object, norm_root: Path | None) -> object:
        if norm_root is None:
            return val
        raw = str(norm_root)
        slash = raw.replace("\\", "/")
        if isinstance(val, str):
            return val.replace(raw, "<PROJ>").replace(slash, "<PROJ>")
        if isinstance(val, dict):
            return {k: _norm_diag_value(v, norm_root) for k, v in sorted(val.items())}
        if isinstance(val, list):
            return [_norm_diag_value(v, norm_root) for v in val]
        return val


    def _extract_diag_signature(
        proc: subprocess.CompletedProcess[str],
        norm_root: Path | None = None,
    ) -> tuple[int, list[tuple[str, str, str, str]]]:
        """Return (returncode, sorted list of (severity, code, span_json, message))."""
        out = _normalize_stdio(proc.stdout).strip()
        pairs: list[tuple[str, str, str, str]] = []
        if out.startswith("{"):
            try:
                doc = json.loads(out)
            except ValueError:
                doc = None
            if isinstance(doc, dict):
                inner_diags: list[object] = []
                raw_inner = doc.get("compiler_report_json")
                if isinstance(raw_inner, str) and raw_inner.strip().startswith("{"):
                    try:
                        inner_doc = json.loads(raw_inner)
                    except ValueError:
                        inner_doc = None
                    if isinstance(inner_doc, dict) and isinstance(inner_doc.get("diagnostics"), list):
                        inner_diags.extend(inner_doc["diagnostics"])
                elif isinstance(raw_inner, dict) and isinstance(raw_inner.get("diagnostics"), list):
                    inner_diags.extend(raw_inner["diagnostics"])
                if not inner_diags and isinstance(doc.get("diagnostics"), list):
                    inner_diags.extend(doc["diagnostics"])
                for d in inner_diags:
                    if isinstance(d, dict):
                        sev = str(d.get("severity", "")).lower()
                        code = str(d.get("code", ""))
                        span_obj = _norm_diag_value(d.get("primary_span") or d.get("span"), norm_root)
                        span_str = json.dumps(span_obj, sort_keys=True)
                        msg = str(_norm_diag_value(str(d.get("message", "")), norm_root))
                        pairs.append((sev, code, span_str, msg))
                pairs.sort()
                return proc.returncode, pairs
        combined = _normalize_stdio(proc.stdout + "\n" + proc.stderr)
        if norm_root is not None:
            combined = str(_norm_diag_value(combined, norm_root))
        for line in combined.splitlines():
            low = line.lower()
            if "error[" in low or "error:" in low:
                pairs.append(("error", "", "", line.strip()))
            elif "warning[" in low or "warning:" in low:
                pairs.append(("warning", "", "", line.strip()))
        pairs.sort()
        return proc.returncode, pairs


    class P11RolloutQualificationTests(unittest.TestCase):
        agni: Path
        work_root: Path
        case_dir: Path
        std_cache: Path
        _seq: int = 0

        @classmethod
        def setUpClass(cls) -> None:
            cls.agni, cls.work_root = _resolve_config()

        def setUp(self) -> None:
            self.case_dir = self.work_root / self._testMethodName
            if self.case_dir.exists():
                shutil.rmtree(self.case_dir)
            self.case_dir.mkdir(parents=True)
            self.std_cache = self.case_dir / "std-cache"
            self.std_cache.mkdir()
            self._seq = 0

        def _next_timings(self, tag: str) -> Path:
            self._seq += 1
            tdir = self.case_dir / "timings"
            tdir.mkdir(exist_ok=True)
            return tdir / f"{self._seq:02d}_{tag}.json"

        def _make_env(
            self,
            *,
            daemon: bool = False,
            daemon_tag: str = "",
            std_cache: Path | None = None,
            extra: dict[str, str] | None = None,
        ) -> dict[str, str]:
            env = dict(os.environ)
            for key in _CLEAN_ENV_KEYS:
                env.pop(key, None)
            env["AGNI_STD_CACHE"] = str(std_cache or self.std_cache)
            if daemon:
                env["AGNI_DAEMON"] = "1"
                env["AGNI_DAEMON_ID"] = f"p11-{daemon_tag}-{os.getpid()}-{time.monotonic_ns()}"
                env["AGNI_DAEMON_IDLE_SECS"] = "30"
            else:
                env["AGNI_DAEMON"] = "off"
            if extra:
                env.update(extra)
            return env

        def _run_agni(
            self,
            args: list[str],
            cwd: Path,
            env: dict[str, str],
            *,
            exe: Path | None = None,
            timeout: int = 180,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(exe or self.agni), *args],
                cwd=str(cwd),
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=timeout,
                check=False,
            )

        def _run_built_exe(
            self,
            exe_path: Path,
            cwd: Path,
            env: dict[str, str] | None = None,
            timeout: int = 60,
        ) -> subprocess.CompletedProcess[str]:
            self.assertTrue(exe_path.is_file(), f"Missing built executable: {exe_path}")
            cwd.mkdir(parents=True, exist_ok=True)
            proc = subprocess.run(
                [str(exe_path)],
                cwd=str(cwd),
                env=env if env is not None else self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=timeout,
                check=False,
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"Built exe failed ({exe_path}): rc={proc.returncode}\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            return proc

        def _assert_cmd_parity(
            self,
            actual: subprocess.CompletedProcess[str],
            oracle: subprocess.CompletedProcess[str],
            label: str,
            *,
            strip_cache_hit: bool = False,
        ) -> None:
            self.assertEqual(
                actual.returncode,
                oracle.returncode,
                f"{label}: rc mismatch actual={actual.returncode} oracle={oracle.returncode}\n"
                f"actual={actual.stdout}\n{actual.stderr}\n"
                f"oracle={oracle.stdout}\n{oracle.stderr}",
            )
            actual_out = _normalize_stdio(actual.stdout)
            oracle_out = _normalize_stdio(oracle.stdout)
            if strip_cache_hit:
                actual_out = actual_out.replace(" (cache hit)", "")
                oracle_out = oracle_out.replace(" (cache hit)", "")
            self.assertEqual(actual_out, oracle_out, f"{label}: stdout mismatch")
            self.assertEqual(
                _normalize_stdio(actual.stderr),
                _normalize_stdio(oracle.stderr),
                f"{label}: stderr mismatch",
            )

        def test_01_check_cache_plus_daemon(self) -> None:
            ws = self.case_dir / "ws"
            src = ws / "src"
            src.mkdir(parents=True)
            manifest = _write_manifest(ws, "p11_t01")
            (src / "math_ops.agni").write_text(
                "module math_ops;\n"
                "pub fn scale(x: i32): i32 {\n"
                "    return (x *% 3) +% 5;\n"
                "}\n",
                encoding="utf-8",
            )
            helper = src / "helper.agni"
            helper.write_text(
                "module helper;\n"
                "import math_ops;\n"
                "pub fn compute(x: i32): i32 {\n"
                "    return math_ops::scale(x) +% 7;\n"
                "}\n",
                encoding="utf-8",
            )
            (src / "main.agni").write_text(
                "module main;\n"
                "import helper;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    let val: i32 = helper::compute(4);\n"
                '    discard io::println($"{val}");\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            daemon_env = self._make_env(
                daemon=True,
                daemon_tag="t01",
                extra={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"},
            )
            self.addCleanup(_daemon_stop, self.agni, daemon_env)

            oracle_env = self._make_env(
                daemon=False,
                extra={
                    "AGNI_INTERNAL_CHECK_CACHE": "off",
                    "AGNI_INTERNAL_TIMINGS_DETAIL": "1",
                },
            )
            cache_dir = self.case_dir / "cache"
            oracle_cache = self.case_dir / "oracle-cache"

            # Cold prime on private daemon.
            t_cold = self._next_timings("t01_cold")
            p_cold = self._run_agni(
                [
                    "check",
                    "--daemon",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(t_cold),
                ],
                ws,
                daemon_env,
            )
            self.assertEqual(p_cold.returncode, 0, p_cold.stdout + p_cold.stderr)

            # Warm repeat: exact check hit on private daemon.
            t_warm = self._next_timings("t01_warm")
            p_warm = self._run_agni(
                [
                    "check",
                    "--daemon",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(t_warm),
                ],
                ws,
                daemon_env,
            )
            self.assertEqual(p_warm.returncode, 0, p_warm.stdout + p_warm.stderr)
            warm_s, warm_d = _read_timings(t_warm)
            self.assertTrue(warm_s.get("cache_hit"), f"expected warm check hit: {warm_s}")
            warm_counters = warm_s.get("counters", {})
            self.assertEqual(warm_counters.get("bodies_checked"), 0, warm_counters)
            self.assertEqual(warm_counters.get("borrow_runs"), 0, warm_counters)
            self.assertEqual(warm_counters.get("cgus_built"), 0, warm_counters)
            self.assertGreaterEqual(
                int(warm_d.get("check_cache", {}).get("exact_hits", 0)),
                1,
                f"expected check_cache.exact_hits >= 1, got {warm_d.get('check_cache')}",
            )
            status = _daemon_status(self.agni, daemon_env)
            self.assertEqual(status.get("status"), "running", f"daemon not running: {status}")

            # 1-body edit invalidates daemon check cache and matches clean oracle.
            helper.write_text(
                "module helper;\n"
                "import math_ops;\n"
                "pub fn compute(x: i32): i32 {\n"
                "    return math_ops::scale(x) +% 19;\n"
                "}\n",
                encoding="utf-8",
            )
            t_edit = self._next_timings("t01_edit")
            p_edit = self._run_agni(
                [
                    "check",
                    "--daemon",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(t_edit),
                ],
                ws,
                daemon_env,
            )
            self.assertEqual(p_edit.returncode, 0, p_edit.stdout + p_edit.stderr)
            edit_s, _ = _read_timings(t_edit)
            self.assertFalse(edit_s.get("cache_hit"), f"edit must invalidate cache: {edit_s}")
            self.assertGreaterEqual(
                int(edit_s.get("counters", {}).get("daemon_program_hit", 0)),
                1,
                f"expected daemon_program_hit >= 1 on edit check, got {edit_s.get('counters')}",
            )
            status_after = _daemon_status(self.agni, daemon_env)
            self.assertEqual(status_after.get("status"), "running", f"daemon stopped: {status_after}")

            p_oracle = self._run_agni(
                [
                    "check",
                    "--no-daemon",
                    "--no-incremental",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                oracle_env,
            )
            self._assert_cmd_parity(p_edit, p_oracle, "t01 edit check vs oracle")

            # Post-edit repeat hits cleanly again.
            t_warm2 = self._next_timings("t01_warm2")
            p_warm2 = self._run_agni(
                [
                    "check",
                    "--daemon",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(t_warm2),
                ],
                ws,
                daemon_env,
            )
            self.assertEqual(p_warm2.returncode, 0, p_warm2.stdout + p_warm2.stderr)
            warm2_s, warm2_d = _read_timings(t_warm2)
            self.assertTrue(warm2_s.get("cache_hit"), f"expected post-edit hit: {warm2_s}")
            self.assertGreaterEqual(
                int(warm2_d.get("check_cache", {}).get("exact_hits", 0)),
                1,
                f"expected post-edit exact_hits >= 1, got {warm2_d.get('check_cache')}",
            )

        def test_02_fn_reuse_plus_instance_memo(self) -> None:
            ws = self.case_dir / "ws"
            src = ws / "src"
            src.mkdir(parents=True)
            manifest = _write_manifest(ws, "p11_t02")

            (src / "gen.agni").write_text(
                "module gen;\n"
                "pub struct Box<T: Copy>: Copy { pub val: T; }\n"
                "pub fn mix<T: Copy>(x: T, acc: i32): i32 {\n"
                "    let b = Box<T> { val: x };\n"
                "    discard b;\n"
                "    return (acc *% 3) +% 5;\n"
                "}\n",
                encoding="utf-8",
            )
            leaf_a = src / "leaf_a.agni"

            def write_leaf_a(delta: int) -> None:
                leaf_a.write_text(
                    "module leaf_a;\n"
                    "import gen;\n"
                    "pub fn calc_a(x: i32): i32 {\n"
                    f"    let t: i32 = gen::mix<i32>(x, x +% {delta});\n"
                    "    return t +% 1;\n"
                    "}\n",
                    encoding="utf-8",
                )

            write_leaf_a(11)
            (src / "leaf_b.agni").write_text(
                "module leaf_b;\n"
                "import gen;\n"
                "pub fn calc_b(x: i64): i32 {\n"
                "    return gen::mix<i64>(x, 17);\n"
                "}\n",
                encoding="utf-8",
            )
            (src / "leaf_c.agni").write_text(
                "module leaf_c;\n"
                "import gen;\n"
                "pub fn calc_c(flag: bool): i32 {\n"
                "    return gen::mix<bool>(flag, 23);\n"
                "}\n",
                encoding="utf-8",
            )
            (src / "main.agni").write_text(
                "module main;\n"
                "import gen;\n"
                "import leaf_a;\n"
                "import leaf_b;\n"
                "import leaf_c;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    var acc: i32 = leaf_a::calc_a(3);\n"
                "    acc = acc +% leaf_b::calc_b(7);\n"
                "    acc = acc +% leaf_c::calc_c(true);\n"
                "    acc = acc +% gen::mix<i32>(9, acc);\n"
                '    discard io::println($"{acc}");\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            inc_cache = self.case_dir / "inc-cache"
            oracle_cache = self.case_dir / "oracle-cache"
            inc_env = self._make_env(extra={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"})
            # Note: codebase env switch for instance/partition memo is AGNI_INTERNAL_PARTITION_MEMO.
            oracle_env = self._make_env(
                extra={
                    "AGNI_INTERNAL_FN_REUSE": "off",
                    "AGNI_INTERNAL_PARTITION_MEMO": "off",
                    "AGNI_INTERNAL_TIMINGS_DETAIL": "1",
                },
            )

            # Cold check & cold build with defaults ON.
            p_cold_chk = self._run_agni(
                ["check", "--manifest-path", str(manifest), "--offline", "--no-daemon", "--cache-dir", str(inc_cache)],
                ws,
                inc_env,
            )
            self.assertEqual(p_cold_chk.returncode, 0, p_cold_chk.stdout + p_cold_chk.stderr)
            p_cold_bld = self._run_agni(
                ["build", "--manifest-path", str(manifest), "--offline", "--no-daemon", "--debug=none", "--cache-dir", str(inc_cache)],
                ws,
                inc_env,
            )
            self.assertEqual(p_cold_bld.returncode, 0, p_cold_bld.stdout + p_cold_bld.stderr)
            exe = _project_exe(ws, "p11_t02", release=False)
            out_v1 = self._run_built_exe(exe, self.case_dir / "run_v1").stdout

            # 1-body edit in non-generic leaf.
            write_leaf_a(29)

            t_inc_chk = self._next_timings("t02_inc_chk")
            p_inc_chk = self._run_agni(
                [
                    "check",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--cache-dir",
                    str(inc_cache),
                    "--timings",
                    str(t_inc_chk),
                ],
                ws,
                inc_env,
            )
            self.assertEqual(p_inc_chk.returncode, 0, p_inc_chk.stdout + p_inc_chk.stderr)
            _, inc_chk_d = _read_timings(t_inc_chk)
            self.assertGreater(
                int(inc_chk_d.get("fn_reuse", {}).get("adopted_hits", 0)),
                0,
                f"expected fn_reuse.adopted_hits > 0, got {inc_chk_d.get('fn_reuse')}",
            )

            p_ora_chk = self._run_agni(
                [
                    "check",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--no-incremental",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                oracle_env,
            )
            self._assert_cmd_parity(p_inc_chk, p_ora_chk, "t02 incremental check vs oracle")

            t_inc_bld = self._next_timings("t02_inc_bld")
            p_inc_bld = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--debug=none",
                    "--cache-dir",
                    str(inc_cache),
                    "--timings",
                    str(t_inc_bld),
                ],
                ws,
                inc_env,
            )
            self.assertEqual(p_inc_bld.returncode, 0, p_inc_bld.stdout + p_inc_bld.stderr)
            _, inc_bld_d = _read_timings(t_inc_bld)
            inc_gen = inc_bld_d.get("generics", {})
            self.assertGreater(
                int(inc_gen.get("partition_memo_reuses", 0)),
                0,
                f"expected generics.partition_memo_reuses > 0, got {inc_gen}",
            )
            self.assertGreater(
                int(inc_gen.get("keys_delta_reused", 0)),
                0,
                f"expected generics.keys_delta_reused > 0, got {inc_gen}",
            )
            out_inc = self._run_built_exe(exe, self.case_dir / "run_inc").stdout
            self.assertNotEqual(out_inc, out_v1, "edit to leaf_a did not change program output")

            p_ora_bld = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--no-incremental",
                    "--debug=none",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                oracle_env,
            )
            self.assertEqual(p_ora_bld.returncode, 0, p_ora_bld.stdout + p_ora_bld.stderr)
            out_oracle = self._run_built_exe(exe, self.case_dir / "run_oracle").stdout
            self.assertEqual(out_inc, out_oracle, "t02 incremental build output != oracle output")

        def test_03_dep_snapshots_plus_dep_edit(self) -> None:
            ws = self.case_dir / "ws"
            dep_dir = ws / "dep"
            app_dir = ws / "app"
            (dep_dir / "src").mkdir(parents=True)
            (app_dir / "src").mkdir(parents=True)

            _write_manifest(dep_dir, "dep", entry=None)
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module dep;\n"
                "pub fn value(x: i32): i32 {\n"
                "    return (x *% 2) +% 11;\n"
                "}\n",
                encoding="utf-8",
            )

            app_manifest = _write_manifest(app_dir, "app", deps={"dep": "../dep"})
            app_main = app_dir / "src" / "main.agni"
            app_main.write_text(
                "module main;\n"
                "import dep;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    let v: i32 = dep::value(5);\n"
                '    discard io::println($"{v}");\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            env = self._make_env(extra={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"})
            inc_cache = self.case_dir / "inc-cache"
            oracle_cache = self.case_dir / "oracle-cache"

            p_fetch = self._run_agni(
                ["fetch", "--manifest-path", str(app_manifest), "--offline"],
                app_dir,
                env,
            )
            self.assertEqual(p_fetch.returncode, 0, p_fetch.stdout + p_fetch.stderr)

            # Cold check publishes dep snapshot.
            t_cold = self._next_timings("t03_cold_chk")
            p_cold = self._run_agni(
                [
                    "check",
                    "--manifest-path",
                    str(app_manifest),
                    "--offline",
                    "--no-daemon",
                    "--cache-dir",
                    str(inc_cache),
                    "--timings",
                    str(t_cold),
                ],
                app_dir,
                env,
            )
            self.assertEqual(p_cold.returncode, 0, p_cold.stdout + p_cold.stderr)

            # Edit app main to miss P02 check cache and force dep snapshot hydration.
            app_main.write_text(
                "module main;\n"
                "import dep;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    let v: i32 = dep::value(6);\n"
                '    discard io::println($"{v}");\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            t_warm = self._next_timings("t03_warm_chk")
            p_warm = self._run_agni(
                [
                    "check",
                    "--manifest-path",
                    str(app_manifest),
                    "--offline",
                    "--no-daemon",
                    "--cache-dir",
                    str(inc_cache),
                    "--timings",
                    str(t_warm),
                ],
                app_dir,
                env,
            )
            self.assertEqual(p_warm.returncode, 0, p_warm.stdout + p_warm.stderr)
            warm_s, _ = _read_timings(t_warm)
            self.assertGreaterEqual(
                int(warm_s.get("counters", {}).get("pkg_snapshot_hits", 0)),
                1,
                f"expected pkg_snapshot_hits >= 1, got {warm_s.get('counters')}",
            )

            # Cold build & verify v1 output: (6 * 2) + 11 = 23.
            p_bld1 = self._run_agni(
                ["build", "--manifest-path", str(app_manifest), "--offline", "--no-daemon", "--debug=none", "--cache-dir", str(inc_cache)],
                app_dir,
                env,
            )
            self.assertEqual(p_bld1.returncode, 0, p_bld1.stdout + p_bld1.stderr)
            exe = _project_exe(app_dir, "app", release=False)
            out_v1 = self._run_built_exe(exe, self.case_dir / "run_v1").stdout
            self.assertEqual(out_v1.strip(), "23")

            # Edit dep public return value (same signature): (6 * 2) + 41 = 53.
            dep_lib.write_text(
                "module dep;\n"
                "pub fn value(x: i32): i32 {\n"
                "    return (x *% 2) +% 41;\n"
                "}\n",
                encoding="utf-8",
            )

            # Rebuild app incrementally and compare against clean --no-incremental oracle.
            p_bld2 = self._run_agni(
                ["build", "--manifest-path", str(app_manifest), "--offline", "--no-daemon", "--debug=none", "--cache-dir", str(inc_cache)],
                app_dir,
                env,
            )
            self.assertEqual(p_bld2.returncode, 0, p_bld2.stdout + p_bld2.stderr)
            out_v2 = self._run_built_exe(exe, self.case_dir / "run_v2").stdout
            self.assertEqual(out_v2.strip(), "53", f"stale dep snapshot: got {out_v2!r}")

            p_ora = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(app_manifest),
                    "--offline",
                    "--no-daemon",
                    "--no-incremental",
                    "--debug=none",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                app_dir,
                env,
            )
            self.assertEqual(p_ora.returncode, 0, p_ora.stdout + p_ora.stderr)
            out_ora = self._run_built_exe(exe, self.case_dir / "run_ora").stdout
            self.assertEqual(out_v2, out_ora)

        def test_04_pgo_use_plus_object_reuse(self) -> None:
            profdata_tool = _resolve_llvm_profdata()
            if profdata_tool is None:
                self.skipTest("llvm-profdata not found")

            ws = self.case_dir / "ws"
            src = ws / "src"
            src.mkdir(parents=True)
            manifest = _write_manifest(ws, "p11_t04")

            (src / "hot.agni").write_text(
                "module hot;\n"
                "@codegen::noinline\n"
                "pub fn step(x: i32): i32 {\n"
                "    var acc: i32 = x +% 17;\n"
                "    acc = (acc *% 31) ^ (acc >> 3);\n"
                "    return acc +% 5;\n"
                "}\n",
                encoding="utf-8",
            )
            aux = src / "aux_mod.agni"

            def write_aux(bias: int) -> None:
                aux.write_text(
                    "module aux_mod;\n"
                    "@codegen::noinline\n"
                    "pub fn tweak(x: i32): i32 {\n"
                    f"    return (x *% 7) +% {bias};\n"
                    "}\n",
                    encoding="utf-8",
                )

            write_aux(3)
            (src / "main.agni").write_text(
                "module main;\n"
                "import hot;\n"
                "import aux_mod;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                "    var acc: i32 = 13;\n"
                "    for (var i: i32 = 0; i < 2000; i += 1) {\n"
                "        acc = acc +% hot::step(acc +% i);\n"
                "    }\n"
                "    acc = acc +% aux_mod::tweak(acc);\n"
                '    discard io::println($"{acc}");\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            env = self._make_env(extra={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"})
            pgo_cache = self.case_dir / "pgo-cache"
            oracle_cache = self.case_dir / "oracle-cache"
            prof_dir = self.case_dir / "profiles"
            prof_dir.mkdir()
            exe = _project_exe(ws, "p11_t04", release=True)

            # Clean baseline oracle (v1).
            p_base = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    "--no-incremental",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                env,
            )
            self.assertEqual(p_base.returncode, 0, p_base.stdout + p_base.stderr)
            base_out_v1 = self._run_built_exe(exe, self.case_dir / "run_base_v1").stdout

            # --pgo-generate -> run -> merge.
            p_gen = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    f"--pgo-generate={prof_dir}",
                    "--cache-dir",
                    str(pgo_cache),
                ],
                ws,
                env,
            )
            self.assertEqual(p_gen.returncode, 0, p_gen.stdout + p_gen.stderr)
            gen_out = self._run_built_exe(exe, self.case_dir / "run_gen").stdout
            self.assertEqual(gen_out, base_out_v1)

            profraws = sorted(prof_dir.glob("*.profraw"))
            self.assertGreaterEqual(len(profraws), 1, f"no .profraw in {prof_dir}")
            profdata = self.case_dir / "merged.profdata"
            merge = subprocess.run(
                [str(profdata_tool), "merge", f"-output={profdata}", *[str(p) for p in profraws]],
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
                check=False,
            )
            self.assertEqual(merge.returncode, 0, merge.stdout + merge.stderr)
            self.assertTrue(profdata.is_file() and profdata.stat().st_size > 0)

            # --pgo-use cold build.
            t_use_cold = self._next_timings("t04_use_cold")
            p_use_cold = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    f"--pgo-use={profdata}",
                    "--cache-dir",
                    str(pgo_cache),
                    "--timings",
                    str(t_use_cold),
                ],
                ws,
                env,
            )
            self.assertEqual(p_use_cold.returncode, 0, p_use_cold.stdout + p_use_cold.stderr)
            use_cold_s, _ = _read_timings(t_use_cold)
            cold_cgus = int(use_cold_s.get("counters", {}).get("cgus_built", 0))
            self.assertGreater(cold_cgus, 0, f"expected cold PGO-use build to build CGUs: {use_cold_s}")
            out_use_cold = self._run_built_exe(exe, self.case_dir / "run_use_cold").stdout
            self.assertEqual(out_use_cold, base_out_v1)

            # Warm no-op rebuild: CGUs reused.
            t_use_warm = self._next_timings("t04_use_warm")
            p_use_warm = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    f"--pgo-use={profdata}",
                    "--cache-dir",
                    str(pgo_cache),
                    "--timings",
                    str(t_use_warm),
                ],
                ws,
                env,
            )
            self.assertEqual(p_use_warm.returncode, 0, p_use_warm.stdout + p_use_warm.stderr)
            use_warm_s, _ = _read_timings(t_use_warm)
            self.assertEqual(
                int(use_warm_s.get("counters", {}).get("cgus_built", -1)),
                0,
                f"expected no-op PGO-use rebuild to reuse all CGUs: {use_warm_s}",
            )
            out_use_warm = self._run_built_exe(exe, self.case_dir / "run_use_warm").stdout
            self.assertEqual(out_use_warm, base_out_v1)

            # 1-body edit in aux_mod: partial CGU reuse & parity with clean oracle.
            write_aux(29)
            t_use_edit = self._next_timings("t04_use_edit")
            p_use_edit = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    f"--pgo-use={profdata}",
                    "--cache-dir",
                    str(pgo_cache),
                    "--timings",
                    str(t_use_edit),
                ],
                ws,
                env,
            )
            self.assertEqual(p_use_edit.returncode, 0, p_use_edit.stdout + p_use_edit.stderr)
            use_edit_s, _ = _read_timings(t_use_edit)
            edit_cgus_built = int(use_edit_s.get("counters", {}).get("cgus_built", 0))
            self.assertGreater(edit_cgus_built, 0, f"expected edit to rebuild >=1 CGU: {use_edit_s}")
            self.assertGreater(
                cold_cgus,
                1,
                f"expected multi-CGU cold build (cold_cgus > 1) to verify partial CGU reuse: {use_cold_s}",
            )
            self.assertLess(
                edit_cgus_built,
                cold_cgus,
                f"expected partial CGU reuse ({edit_cgus_built} < {cold_cgus}): {use_edit_s}",
            )
            out_use_edit = self._run_built_exe(exe, self.case_dir / "run_use_edit").stdout
            self.assertNotEqual(out_use_edit, base_out_v1)

            p_base_v2 = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    "--no-incremental",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                env,
            )
            self.assertEqual(p_base_v2.returncode, 0, p_base_v2.stdout + p_base_v2.stderr)
            base_out_v2 = self._run_built_exe(exe, self.case_dir / "run_base_v2").stdout
            self.assertEqual(out_use_edit, base_out_v2)

        def test_05_parallel_coop_admission_plus_tight_mem_and_errors(self) -> None:
            def gen_12_mod(root: Path, pkg: str, *, with_errors: bool) -> Path:
                src = root / "src"
                src.mkdir(parents=True, exist_ok=True)
                manifest = _write_manifest(root, pkg)
                for m in range(12):
                    if with_errors and m in (3, 9):
                        body = (
                            f"module m{m};\n"
                            f"pub fn step_{m}(x: i32): i32 {{\n"
                            f'    let wrong: i32 = "bad_{m}";\n'
                            f"    return x +% wrong;\n"
                            f"}}\n"
                        )
                    else:
                        body = (
                            f"module m{m};\n"
                            "@codegen::noinline\n"
                            f"pub fn step_{m}(x: i32): i32 {{\n"
                            f"    var acc: i32 = x +% {m * 11 + 3};\n"
                            f"    acc = (acc *% {(m % 5) * 2 + 3}) ^ (acc >> 2);\n"
                            f"    return acc +% {m + 7};\n"
                            f"}}\n"
                        )
                    (src / f"m{m}.agni").write_text(body, encoding="utf-8")
                main_lines = ["module main;"]
                for m in range(12):
                    main_lines.append(f"import m{m};")
                main_lines.extend(["import std::io;", "fn main(): i32 {", "    var acc: i32 = 17;"])
                for m in range(12):
                    main_lines.append(f"    acc = acc +% m{m}::step_{m}(acc +% {m});")
                main_lines.extend(['    discard io::println($"{acc}");', "    return 0;", "}"])
                (src / "main.agni").write_text("\n".join(main_lines) + "\n", encoding="utf-8")
                return manifest

            # Valid 12-module build: -j 8 + tight 64 MiB transient budget vs -j 1 oracle.
            ws_j1 = self.case_dir / "ws_j1"
            ws_j8 = self.case_dir / "ws_j8"
            m_j1 = gen_12_mod(ws_j1, "p11_t05", with_errors=False)
            m_j8 = gen_12_mod(ws_j8, "p11_t05", with_errors=False)

            env_j1 = self._make_env()
            env_j8 = self._make_env(
                extra={
                    "AGNI_INTERNAL_TRANSIENT_MEM_MIB": "64",
                    "AGNI_INTERNAL_SCHED_TRACE": "1",
                    "AGNI_INTERNAL_TIMINGS_DETAIL": "1",
                },
            )

            p_j1 = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(m_j1),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    "--no-incremental",
                    "--cache-dir",
                    str(self.case_dir / "cache_j1"),
                    "-j",
                    "1",
                ],
                ws_j1,
                env_j1,
            )
            self.assertEqual(p_j1.returncode, 0, p_j1.stdout + p_j1.stderr)
            out_j1 = self._run_built_exe(
                _project_exe(ws_j1, "p11_t05", release=True), self.case_dir / "run_j1"
            ).stdout

            t_j8 = self._next_timings("t05_j8_tight_mem")
            p_j8 = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(m_j8),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    "--cache-dir",
                    str(self.case_dir / "cache_j8"),
                    "-j",
                    "8",
                    "--timings",
                    str(t_j8),
                ],
                ws_j8,
                env_j8,
            )
            self.assertEqual(p_j8.returncode, 0, p_j8.stdout + p_j8.stderr)
            _, j8_d = _read_timings(t_j8)
            sched = j8_d.get("scheduler", {})
            self.assertTrue(
                sched.get("coop_admission") is True,
                f"expected scheduler.coop_admission == True, got {sched!r}",
            )
            self.assertGreater(
                int(sched.get("memory_clamped_leases", 0)),
                0,
                f"expected memory_clamped_leases > 0 under 64 MiB cap, got {sched!r}",
            )
            self.assertEqual(
                sched.get("active_cpu_permits"),
                0,
                f"leaked active_cpu_permits: {sched!r}",
            )
            self.assertEqual(
                sched.get("active_transient_bytes"),
                0,
                f"leaked active_transient_bytes: {sched!r}",
            )
            out_j8 = self._run_built_exe(
                _project_exe(ws_j8, "p11_t05", release=True), self.case_dir / "run_j8"
            ).stdout
            self.assertEqual(out_j8, out_j1)

            # Error parity: -j 8 + tight mem vs -j 1 clean oracle.
            diags: dict[str, str] = {}
            for label, jobs, env in (("j1", 1, env_j1), ("j8", 8, env_j8)):
                err_dir = self.case_dir / f"err_{label}"
                err_manifest = gen_12_mod(err_dir, "p11_t05_err", with_errors=True)
                cmd = [
                    "build",
                    "--manifest-path",
                    str(err_manifest),
                    "--offline",
                    "--no-daemon",
                    "--release",
                    "--debug=none",
                    "--cache-dir",
                    str(self.case_dir / f"err_cache_{label}"),
                    "-j",
                    str(jobs),
                ]
                if jobs == 1:
                    cmd.append("--no-incremental")
                proc = self._run_agni(cmd, err_dir, env)
                self.assertNotEqual(proc.returncode, 0, f"expected error failure for {label}")
                norm = _normalize_stdio(proc.stdout + proc.stderr)
                norm = norm.replace(str(err_dir), "<PROJ>")
                norm = norm.replace(str(err_dir).replace("\\", "/"), "<PROJ>")
                diags[label] = norm
            self.assertEqual(diags["j8"], diags["j1"], "t05 diagnostic mismatch j8 vs j1")

        def test_06_all_features_integrated_with_verify_incremental(self) -> None:
            ws = self.case_dir / "ws"
            src = ws / "src"
            src.mkdir(parents=True)
            manifest = _write_manifest(ws, "p11_t06")

            (src / "gen.agni").write_text(
                "module gen;\n"
                "pub fn wrap<T: Copy>(v: T, k: i32): i32 {\n"
                "    discard v;\n"
                "    return (k *% 5) +% 3;\n"
                "}\n",
                encoding="utf-8",
            )

            def write_mod(m: int, delta: int) -> None:
                (src / f"m{m}.agni").write_text(
                    f"module m{m};\n"
                    "import gen;\n"
                    f"pub fn compute_{m}(x: i32): i32 {{\n"
                    f"    var v: i32 = (x *% {m + 2}) +% {delta};\n"
                    f"    v = v +% gen::wrap<i32>(x, v);\n"
                    f"    return v;\n"
                    f"}}\n",
                    encoding="utf-8",
                )

            for m in range(7):
                write_mod(m, m * 7 + 1)

            main_lines = ["module main;", "import gen;"]
            for m in range(7):
                main_lines.append(f"import m{m};")
            main_lines.extend(["import std::io;", "fn main(): i32 {", "    var acc: i32 = 9;"])
            for m in range(7):
                main_lines.append(f"    acc = acc +% m{m}::compute_{m}(acc +% {m});")
            main_lines.extend(['    discard io::println($"{acc}");', "    return 0;", "}"])
            (src / "main.agni").write_text("\n".join(main_lines) + "\n", encoding="utf-8")

            env = self._make_env()
            inc_cache = self.case_dir / "inc-cache"
            oracle_cache = self.case_dir / "oracle-cache"
            exe = _project_exe(ws, "p11_t06", release=False)

            # Cold build with all P00-P10 defaults enabled.
            p_cold = self._run_agni(
                ["build", "--manifest-path", str(manifest), "--offline", "--no-daemon", "--debug=none", "--cache-dir", str(inc_cache)],
                ws,
                env,
            )
            self.assertEqual(p_cold.returncode, 0, p_cold.stdout + p_cold.stderr)
            out_v1 = self._run_built_exe(exe, self.case_dir / "run_v1").stdout

            # 1-body edit in m3, then build --verify-incremental.
            write_mod(3, 97)
            p_ver = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--debug=none",
                    "--verify-incremental",
                    "--cache-dir",
                    str(inc_cache),
                ],
                ws,
                env,
            )
            self.assertEqual(
                p_ver.returncode,
                0,
                f"--verify-incremental failed:\nSTDOUT:\n{p_ver.stdout}\nSTDERR:\n{p_ver.stderr}",
            )
            out_ver = self._run_built_exe(exe, self.case_dir / "run_ver").stdout
            self.assertNotEqual(out_ver, out_v1)

            p_ora = self._run_agni(
                [
                    "build",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--no-incremental",
                    "--debug=none",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                env,
            )
            self.assertEqual(p_ora.returncode, 0, p_ora.stdout + p_ora.stderr)
            out_ora = self._run_built_exe(exe, self.case_dir / "run_ora").stdout
            self.assertEqual(out_ver, out_ora)

            # Check parity after edit.
            p_chk = self._run_agni(
                ["check", "--manifest-path", str(manifest), "--offline", "--no-daemon", "--cache-dir", str(inc_cache)],
                ws,
                env,
            )
            p_chk_ora = self._run_agni(
                [
                    "check",
                    "--manifest-path",
                    str(manifest),
                    "--offline",
                    "--no-daemon",
                    "--no-incremental",
                    "--cache-dir",
                    str(oracle_cache),
                ],
                ws,
                env,
            )
            self._assert_cmd_parity(p_chk, p_chk_ora, "t06 check parity")

        def test_07_downgrade_and_reupgrade_cache_compat(self) -> None:
            baseline = _resolve_baseline_bin()
            if baseline is None:
                self.skipTest(
                    "No baseline binary found (set AGNI_BASELINE_BIN or build build-p00-baseline/agni)"
                )
            probe_dir = self.case_dir / "baseline_probe"
            (probe_dir / "src").mkdir(parents=True, exist_ok=True)
            probe_manifest = _write_manifest(probe_dir, "p11_probe")
            (probe_dir / "src" / "main.agni").write_text(
                "module main;\nimport std::io;\nfn main(): i32 { discard io::println(\"ok\"); return 0; }\n",
                encoding="utf-8",
            )
            probe_res = self._run_agni(
                ["check", "--manifest-path", str(probe_manifest), "--offline", "--no-daemon"],
                probe_dir,
                self._make_env(),
                exe=baseline,
            )
            if probe_res.returncode != 0 and "stdlib" in probe_res.stderr:
                self.skipTest(
                    f"Baseline binary {baseline} predates current stdlib syntax (re-build baseline on current main)"
                )

            def write_proj(root: Path, delta: int) -> tuple[Path, Path]:
                src = root / "src"
                src.mkdir(parents=True, exist_ok=True)
                manifest = _write_manifest(root, "p11_t07")
                lib = src / "lib_mod.agni"
                lib.write_text(
                    "module lib_mod;\n"
                    "pub fn add_bias(x: i32): i32 {\n"
                    f"    return x +% {delta};\n"
                    "}\n",
                    encoding="utf-8",
                )
                (src / "mid.agni").write_text(
                    "module mid;\n"
                    "import lib_mod;\n"
                    "pub fn run_mid(x: i32): i32 {\n"
                    "    return lib_mod::add_bias(x) *% 2;\n"
                    "}\n",
                    encoding="utf-8",
                )
                (src / "main.agni").write_text(
                    "module main;\n"
                    "import mid;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    "    let r: i32 = mid::run_mid(10);\n"
                    '    discard io::println($"{r}");\n'
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                return manifest, lib

            def build_and_check(
                label: str,
                compiler: Path,
                ws: Path,
                manifest: Path,
                shared_cache: Path,
                shared_std_cache: Path,
                expected: str,
            ) -> None:
                env = self._make_env(std_cache=shared_std_cache)
                proc = self._run_agni(
                    [
                        "build",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--no-daemon",
                        "--debug=none",
                        "--cache-dir",
                        str(shared_cache),
                    ],
                    ws,
                    env,
                    exe=compiler,
                )
                self.assertEqual(
                    proc.returncode,
                    0,
                    f"{label} build failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
                )
                exe = _project_exe(ws, "p11_t07", release=False)
                run = self._run_built_exe(exe, self.case_dir / f"run_{label}", env=env)
                self.assertEqual(
                    run.stdout.strip(),
                    expected,
                    f"{label}: expected {expected!r}, got {run.stdout!r}",
                )

            # Order A: candidate -> P00 -> candidate -> edit -> candidate (shared cache untouched).
            ws_a = self.case_dir / "order_a"
            cache_a = self.case_dir / "shared_cache_a"
            std_a = self.case_dir / "shared_std_a"
            std_a.mkdir()
            manifest_a, lib_a = write_proj(ws_a, 5)  # (10 + 5) * 2 = 30
            build_and_check("A1_cand", self.agni, ws_a, manifest_a, cache_a, std_a, "30")
            build_and_check("A2_p00", baseline, ws_a, manifest_a, cache_a, std_a, "30")
            build_and_check("A3_cand", self.agni, ws_a, manifest_a, cache_a, std_a, "30")
            lib_a.write_text(
                "module lib_mod;\npub fn add_bias(x: i32): i32 {\n    return x +% 12;\n}\n",
                encoding="utf-8",
            )  # (10 + 12) * 2 = 44
            build_and_check("A4_cand_edit", self.agni, ws_a, manifest_a, cache_a, std_a, "44")

            # Order B: P00 -> candidate -> P00 -> edit -> P00 (shared cache untouched).
            ws_b = self.case_dir / "order_b"
            cache_b = self.case_dir / "shared_cache_b"
            std_b = self.case_dir / "shared_std_b"
            std_b.mkdir()
            manifest_b, lib_b = write_proj(ws_b, 5)  # (10 + 5) * 2 = 30
            build_and_check("B1_p00", baseline, ws_b, manifest_b, cache_b, std_b, "30")
            build_and_check("B2_cand", self.agni, ws_b, manifest_b, cache_b, std_b, "30")
            build_and_check("B3_p00", baseline, ws_b, manifest_b, cache_b, std_b, "30")
            lib_b.write_text(
                "module lib_mod;\npub fn add_bias(x: i32): i32 {\n    return x +% 17;\n}\n",
                encoding="utf-8",
            )  # (10 + 17) * 2 = 54
            build_and_check("B4_p00_edit", baseline, ws_b, manifest_b, cache_b, std_b, "54")

        def test_08_seeded_check_warning_repair_differential(self) -> None:
            ws = self.case_dir / "ws"
            src = ws / "src"
            src.mkdir(parents=True)
            manifest = _write_manifest(ws, "p11_t08")

            def render_mod(name: str, state: str, val: int) -> str:
                if state == "valid":
                    return (
                        f"module {name};\n"
                        f"pub fn compute(x: i32): i32 {{\n"
                        f"    return (x *% 3) +% {val};\n"
                        f"}}\n"
                    )
                if state == "warn":
                    return (
                        f"module {name};\n"
                        '@deprecated("use v2")\n'
                        f"pub fn compute(x: i32): i32 {{\n"
                        f"    return (x *% 3) +% {val};\n"
                        f"}}\n"
                    )
                if state == "type_err":
                    return (
                        f"module {name};\n"
                        f"pub fn compute(x: i32): i32 {{\n"
                        f'    let bad: i32 = "err_{val}";\n'
                        f"    return x +% bad;\n"
                        f"}}\n"
                    )
                # syntax_err
                return (
                    f"module {name};\n"
                    f"pub fn compute(x: i32): i32 {{\n"
                    f"    return (x *% 3 +% {val}\n"
                    f"}}\n"
                )

            mod_names = ("m0", "m1", "m2")
            mod_state = {m: ("valid", idx + 1) for idx, m in enumerate(mod_names)}
            for m, (st, v) in mod_state.items():
                (src / f"{m}.agni").write_text(render_mod(m, st, v), encoding="utf-8")

            main_path = src / "main.agni"

            def write_main(extra: int) -> None:
                main_path.write_text(
                    "module main;\n"
                    "import m0;\n"
                    "import m1;\n"
                    "import m2;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    f"    let r: i32 = m0::compute(1) +% m1::compute(2) +% m2::compute({extra});\n"
                    '    discard io::println($"{r}");\n'
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )

            write_main(3)

            inc_cache = self.case_dir / "inc-cache"
            inc_env = self._make_env()
            oracle_env = self._make_env(
                extra={
                    "AGNI_INTERNAL_CHECK_CACHE": "off",
                    "AGNI_INTERNAL_FN_REUSE": "off",
                    "AGNI_INTERNAL_PARTITION_MEMO": "off",
                },
            )

            rng = random.Random(20260411)
            actions = (
                "valid_body",
                "warn",
                "type_err",
                "syntax_err",
                "repair",
                "noop_touch",
            )
            # Ensure all action classes occur deterministically while keeping rng seeded.
            schedule = list(actions) + [rng.choice(actions) for _ in range(20 - len(actions))]
            rng.shuffle(schedule)
            self.assertEqual(len(schedule), 20)

            warn_steps_observed = 0
            error_steps_observed = 0
            clean_steps_observed = 0
            for step, action in enumerate(schedule, start=1):
                target = rng.choice(mod_names)
                path = src / f"{target}.agni"
                if action == "valid_body":
                    val = rng.randint(1, 200)
                    mod_state[target] = ("valid", val)
                    path.write_text(render_mod(target, "valid", val), encoding="utf-8")
                elif action == "warn":
                    val = rng.randint(1, 200)
                    mod_state[target] = ("warn", val)
                    path.write_text(render_mod(target, "warn", val), encoding="utf-8")
                elif action == "type_err":
                    val = rng.randint(1, 200)
                    mod_state[target] = ("type_err", val)
                    path.write_text(render_mod(target, "type_err", val), encoding="utf-8")
                elif action == "syntax_err":
                    val = rng.randint(1, 200)
                    mod_state[target] = ("syntax_err", val)
                    path.write_text(render_mod(target, "syntax_err", val), encoding="utf-8")
                elif action == "repair":
                    val = rng.randint(1, 200)
                    mod_state[target] = ("valid", val)
                    path.write_text(render_mod(target, "valid", val), encoding="utf-8")
                else:  # noop_touch
                    st, val = mod_state[target]
                    path.write_text(render_mod(target, st, val), encoding="utf-8")

                fresh_cache = self.case_dir / f"oracle_cache_{step:02d}"
                p_inc = self._run_agni(
                    [
                        "check",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--no-daemon",
                        "--json",
                        "--cache-dir",
                        str(inc_cache),
                    ],
                    ws,
                    inc_env,
                )
                p_ora = self._run_agni(
                    [
                        "check",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--no-daemon",
                        "--no-incremental",
                        "--json",
                        "--cache-dir",
                        str(fresh_cache),
                    ],
                    ws,
                    oracle_env,
                )
                sig_inc = _extract_diag_signature(p_inc, norm_root=ws)
                sig_ora = _extract_diag_signature(p_ora, norm_root=ws)
                self.assertEqual(
                    sig_inc,
                    sig_ora,
                    f"step {step:02d} ({action} on {target}): mismatch\n"
                    f"inc={sig_inc}\nora={sig_ora}\n"
                    f"inc_out={p_inc.stdout}\ninc_err={p_inc.stderr}\n"
                    f"ora_out={p_ora.stdout}\nora_err={p_ora.stderr}",
                )
                rc, diags = sig_inc
                has_err = any(sev == "error" for sev, _, _, _ in diags)
                has_warn = any(sev == "warning" for sev, _, _, _ in diags)
                if action in ("type_err", "syntax_err"):
                    self.assertNotEqual(rc, 0, f"step {step:02d} ({action}) expected nonzero exit")
                    self.assertTrue(has_err, f"step {step:02d} ({action}) emitted no error diag: {diags}")
                    error_steps_observed += 1
                elif action == "warn" and all(st not in ("type_err", "syntax_err") for st, _ in mod_state.values()):
                    self.assertEqual(rc, 0, f"step {step:02d} (warn) expected exit 0: {diags}")
                    self.assertTrue(has_warn, f"step {step:02d} (warn) emitted no warning diag: {diags}")
                    warn_steps_observed += 1
                elif rc == 0 and not has_err and not has_warn:
                    clean_steps_observed += 1
                elif has_warn:
                    warn_steps_observed += 1
                elif has_err:
                    error_steps_observed += 1
            self.assertGreaterEqual(warn_steps_observed, 1, "expected at least one warning step observed")
            self.assertGreaterEqual(error_steps_observed, 1, "expected at least one error step observed")
            self.assertGreaterEqual(clean_steps_observed, 1, "expected at least one clean step observed")


    def _pop_cli_config() -> list[str]:
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-") and Path(args[0]).is_file():
            AGNI_BIN = Path(args.pop(0)).resolve(strict=True)
            if args and not args[0].startswith("-"):
                WORK_ROOT = Path(args.pop(0)).resolve()
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return [sys.argv[0], *args]

    return [("RolloutQualificationTests", P11RolloutQualificationTests)]


def _section_daemon_warm() -> list[tuple[str, type[unittest.TestCase]]]:
    """Perf Track 3 tests: resident daemon in-memory snapshot cache (`std.agnimod` & `.agnipkgmod`),
invalidation soundness, idle-timeout/directory-lock hygiene, and warm latency measurement."""

    import json
    import os
    from pathlib import Path
    import shutil
    import statistics
    import subprocess
    import sys
    import tempfile
    import time
    import unittest


    AGNI_BIN = get_compiler()


    def make_daemon_env(std_cache: Path, tag: str, idle_secs: int = 30) -> dict:
        env = dict(os.environ)
        env["AGNI_DAEMON"] = "1"
        env["AGNI_DAEMON_ID"] = f"t3-{tag}-{os.getpid()}-{time.monotonic_ns()}"
        env["AGNI_DAEMON_IDLE_SECS"] = str(idle_secs)
        env["AGNI_STD_CACHE"] = str(std_cache)
        return env


    def daemon_status_json(env: dict) -> dict:
        res = subprocess.run(
            [str(AGNI_BIN), "--daemon-status", "--json"],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        if res.returncode != 0:
            raise AssertionError(f"--daemon-status failed: {res.stdout}\n{res.stderr}")
        return json.loads(res.stdout)


    class DaemonWarmSnapshotCacheTests(unittest.TestCase):
        def test_pkg_snapshot_warm_mem_hit_and_invalidation(self):
            work = Path(tempfile.mkdtemp(prefix="t3_pkg_snap_"))
            env = make_daemon_env(work / "std-cache", "pkg")
            trace_env = dict(env, AGNI_DAEMON_SNAPSHOT_TRACE="1")
            try:
                ws = work / "ws"
                (ws / "dep" / "src").mkdir(parents=True)
                (ws / "app1" / "src").mkdir(parents=True)
                (ws / "app2" / "src").mkdir(parents=True)

                (ws / "dep" / "agni.toml").write_text(
                    '[package]\nname = "dep"\nversion = "0.1.0"\n', encoding="utf-8"
                )
                dep_lines = ["module dep;"]
                for k in range(1, 61):
                    dep_lines.append(f"pub struct Box_{k} {{ pub a: i32; pub b: i32; }}")
                    dep_lines.append(f"pub fn calc_{k}(x: i32): i32 {{ return x + {k}; }}")
                (ws / "dep" / "src" / "lib.agni").write_text(
                    "\n".join(dep_lines) + "\n", encoding="utf-8"
                )

                for app_name, arg in (("app1", 10), ("app2", 20)):
                    (ws / app_name / "agni.toml").write_text(
                        f'[package]\nname = "{app_name}"\nversion = "0.1.0"\n\n'
                        '[dependencies]\ndep = { path = "../dep" }\n',
                        encoding="utf-8",
                    )
                    (ws / app_name / "src" / "main.agni").write_text(
                        f"module main;\nimport dep;\n"
                        f"fn main(): i32 {{ return dep::calc_1({arg}) + dep::calc_60(5); }}\n",
                        encoding="utf-8",
                    )
                    rf = subprocess.run(
                        [str(AGNI_BIN), "fetch"],
                        cwd=ws / app_name,
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=60,
                    )
                    self.assertEqual(rf.returncode, 0, rf.stdout + rf.stderr)

                # Cold check on app1 populates `.agnipkgmod` on disk and in daemon RAM cache.
                r1 = subprocess.run(
                    [str(AGNI_BIN), "check", "--daemon"],
                    cwd=ws / "app1",
                    env=trace_env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
                pkg_snaps = list((ws / "app1").rglob("*.agnipkgmod"))
                self.assertTrue(pkg_snaps, "Expected `.agnipkgmod` snapshot to be published")

                # Warm check on app1 with a different root edit (forcing WarmProgramCache miss or
                # fresh load via `--no-incremental`? No, edit a second entry file or switch roots!).
                # Specifically, add a second check pass after editing app1/src/main.agni to add a new
                # import/change that triggers package snapshot lookup; also check repeated checks via
                # app1 after clearing WarmProgramCache by checking app2 and then editing app1.
                warm_ms = []
                for k in range(1, 6):
                    # Force WarmProgramCache miss by adding/removing a sibling module probe.
                    probe_file = ws / "app1" / "src" / f"extra_{k}.agni"
                    probe_file.write_text(f"module extra_{k};\npub fn v(): i32 {{ return {k}; }}\n",
                                          encoding="utf-8")
                    (ws / "app1" / "src" / "main.agni").write_text(
                        f"module main;\nimport dep;\nimport extra_{k};\n"
                        f"fn main(): i32 {{ return dep::calc_1({k}) + extra_{k}::v(); }}\n",
                        encoding="utf-8",
                    )
                    t0 = time.perf_counter()
                    rw = subprocess.run(
                        [str(AGNI_BIN), "check", "--daemon"],
                        cwd=ws / "app1",
                        env=trace_env,
                        capture_output=True,
                        text=True,
                        timeout=60,
                    )
                    warm_ms.append((time.perf_counter() - t0) * 1000.0)
                    self.assertEqual(rw.returncode, 0, rw.stdout + rw.stderr)

                status = daemon_status_json(env)
                self.assertEqual(status.get("status"), "running")
                hits_before_edit = int(status.get("daemon_snapshot_mem_hit", 0))
                self.assertGreater(
                    hits_before_edit,
                    0,
                    f"Expected daemon_snapshot_mem_hit > 0, got status={status}",
                )

                # Invalidation check 1: corrupting `.agnipkgmod` on disk must invalidate RAM cache and
                # still succeed via clean fallback + republish (no stale RAM hit!).
                for snap in (ws / "app1").rglob("*.agnipkgmod"):
                    raw = bytearray(snap.read_bytes())
                    self.assertGreater(len(raw), 64)
                    raw[48] ^= 0xFF
                    snap.write_bytes(bytes(raw))

                probe_corrupt = ws / "app1" / "src" / "extra_corrupt.agni"
                probe_corrupt.write_text("module extra_corrupt;\npub fn v(): i32 { return 77; }\n",
                                         encoding="utf-8")
                (ws / "app1" / "src" / "main.agni").write_text(
                    "module main;\nimport dep;\nimport extra_corrupt;\n"
                    "fn main(): i32 { return dep::calc_1(1) + extra_corrupt::v(); }\n",
                    encoding="utf-8",
                )
                rc = subprocess.run(
                    [str(AGNI_BIN), "check", "--daemon"],
                    cwd=ws / "app1",
                    env=trace_env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(rc.returncode, 0, rc.stdout + rc.stderr)
                self.assertIn("daemon-snapshot miss kind=pkg", rc.stderr)
                self.assertIn("reason=content_changed", rc.stderr)

                # Invalidation check 2: editing dep/src/lib.agni to add a new public function must be
                # immediately visible on the next warm daemon check.
                (ws / "dep" / "src" / "lib.agni").write_text(
                    "\n".join(dep_lines) + "\npub fn newly_added(x: i32): i32 { return x + 999; }\n",
                    encoding="utf-8",
                )
                (ws / "app1" / "src" / "main.agni").write_text(
                    "module main;\nimport dep;\nfn main(): i32 { return dep::newly_added(1); }\n",
                    encoding="utf-8",
                )
                re = subprocess.run(
                    [str(AGNI_BIN), "check", "--daemon"],
                    cwd=ws / "app1",
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(re.returncode, 0, re.stdout + re.stderr)
                print(
                    f"PERF_PKG_WARM_CHECK: hits={hits_before_edit} "
                    f"wall_ms={[round(x, 2) for x in warm_ms]} "
                    f"median={statistics.median(warm_ms):.2f}ms"
                )
            finally:
                subprocess.run([str(AGNI_BIN), "--daemon-stop"], env=env, capture_output=True)
                shutil.rmtree(work, ignore_errors=True)

        def test_std_snapshot_warm_mem_hit_and_invalidation(self):
            work = Path(tempfile.mkdtemp(prefix="t3_std_snap_"))
            env = make_daemon_env(work / "std-cache", "std")
            trace_env = dict(env, AGNI_DAEMON_SNAPSHOT_TRACE="1")
            try:
                files = []
                for i in range(6):
                    p = work / f"app_{i}.agni"
                    p.write_text(
                        f"module app_{i};\n"
                        "import std::json;\n"
                        "import std::string;\n"
                        f'fn main(): i32 {{ let s = std::string::String::from("hello"); '
                        f"return (s.len() as i32) + {i}; }}\n",
                        encoding="utf-8",
                    )
                    files.append(p)

                # Cold build publishes `std.agnimod`.
                r0 = subprocess.run(
                    [str(AGNI_BIN), "build", "--daemon", str(files[0]), "-o", str(work / "a0.exe")],
                    cwd=work,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
                snaps = list((work / "std-cache").rglob("*.agnimod"))
                self.assertTrue(snaps, "Expected std.agnimod to be published")

                # Warm builds on distinct roots hit in-memory `std.agnimod` cache after first load.
                load_ms = []
                wall_ms = []
                for i in range(1, 6):
                    tp = work / f"t{i}.json"
                    t0 = time.perf_counter()
                    r = subprocess.run(
                        [
                            str(AGNI_BIN),
                            "build",
                            "--daemon",
                            str(files[i]),
                            "-o",
                            str(work / f"a{i}.exe"),
                            "--timings",
                            str(tp),
                        ],
                        cwd=work,
                        env=trace_env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    wall_ms.append((time.perf_counter() - t0) * 1000.0)
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    tjson = json.loads(tp.read_text(encoding="utf-8"))
                    load_ms.append(tjson["milliseconds"].get("load_modules.std_snapshot", 0.0))

                status = daemon_status_json(env)
                hits = int(status.get("daemon_snapshot_mem_hit", 0))
                self.assertGreaterEqual(
                    hits, 4, f"Expected >= 4 std.agnimod in-memory hits, got status={status}"
                )

                # Corrupt `std.agnimod` on disk -> MAC fails -> in-memory cache is NOT reused -> clean
                # fallback & self-heal!
                for s in snaps:
                    raw = bytearray(s.read_bytes())
                    raw[48] ^= 0xAA
                    s.write_bytes(bytes(raw))

                p_heal = work / "app_heal.agni"
                p_heal.write_text(
                    "module app_heal;\nimport std::string;\n"
                    'fn main(): i32 { let s = std::string::String::from("ok"); return s.len() as i32; }\n',
                    encoding="utf-8",
                )
                rh = subprocess.run(
                    [str(AGNI_BIN), "build", "--daemon", str(p_heal), "-o", str(work / "heal.exe")],
                    cwd=work,
                    env=trace_env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(rh.returncode, 0, rh.stdout + rh.stderr)
                self.assertNotIn("daemon-snapshot hit kind=std", rh.stderr)

                print(
                    f"PERF_STD_WARM_BUILD: hits={hits} "
                    f"std_snapshot_load_ms={[round(x, 2) for x in load_ms]} "
                    f"median_load={statistics.median(load_ms[1:]):.2f}ms "
                    f"median_wall={statistics.median(wall_ms[1:]):.2f}ms"
                )
            finally:
                subprocess.run([str(AGNI_BIN), "--daemon-stop"], env=env, capture_output=True)
                shutil.rmtree(work, ignore_errors=True)

        def test_daemon_idle_timeout_and_no_directory_lock(self):
            work = Path(tempfile.mkdtemp(prefix="t3_hygiene_"))
            locked_dir = work / "ephemeral_project"
            locked_dir.mkdir(parents=True)
            env = make_daemon_env(work / "std-cache", "hygiene", idle_secs=2)
            try:
                proc = subprocess.Popen(
                    [str(AGNI_BIN), "--daemon-serve", "--idle-timeout=2"],
                    cwd=locked_dir,
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    ready = False
                    deadline = time.monotonic() + 10.0
                    while time.monotonic() < deadline:
                        st = subprocess.run(
                            [str(AGNI_BIN), "--daemon-status", "--json"],
                            env=env,
                            capture_output=True,
                            text=True,
                            timeout=10,
                        )
                        if st.returncode == 0 and json.loads(st.stdout).get("status") == "running":
                            ready = True
                            break
                        time.sleep(0.05)
                    self.assertTrue(ready, "Daemon did not become ready")

                    # Because the daemon switched to a neutral working directory, `locked_dir` must be
                    # removable EVEN WHILE THE DAEMON IS STILL RUNNING!
                    shutil.rmtree(locked_dir)
                    self.assertFalse(locked_dir.exists(), "Daemon locked caller working directory!")

                    # Daemon must auto-exit cleanly with code 0 after idle timeout (2s).
                    rc = proc.wait(timeout=15)
                    stderr_text = proc.stderr.read() if proc.stderr else ""
                    self.assertEqual(rc, 0, f"Daemon exited with {rc}: {stderr_text}")
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait(timeout=5)
                    if proc.stdout:
                        proc.stdout.close()
                    if proc.stderr:
                        proc.stderr.close()
            finally:
                subprocess.run([str(AGNI_BIN), "--daemon-stop"], env=env, capture_output=True)
                shutil.rmtree(work, ignore_errors=True)

    return [("DaemonWarmSnapshotCacheTests", DaemonWarmSnapshotCacheTests)]


def _section_fast_x64() -> list[tuple[str, type[unittest.TestCase]]]:
    """Perf Track 2: fast-x64 default-on backend selection, cache isolation, and ABI parity."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    COMPILER = get_compiler()
    WORK_ARG = get_work_dir()


    PARITY_SOURCE = r"""module main;

extern C fn printf(fmt: const u8*, ...): c_int;

struct Empty {}

struct Vec3f {
    x: f32;
    y: f32;
    z: f32;
}

struct Vec4f {
    x: f32;
    y: f32;
    z: f32;
    w: f32;
}

struct Vec3d {
    x: f64;
    y: f64;
    z: f64;
}

struct Inner {
    a: i32;
    b: i32;
}

struct Outer {
    inner: Inner;
    scale: f64;
}

@codegen::noinline fn make_vec3f(x: f32, y: f32, z: f32): Vec3f {
    return Vec3f { x: x, y: y, z: z };
}

@codegen::noinline fn make_vec4f(x: f32, y: f32, z: f32, w: f32): Vec4f {
    return Vec4f { x: x, y: y, z: z, w: w };
}

@codegen::noinline fn make_vec3d(x: f64, y: f64, z: f64): Vec3d {
    return Vec3d { x: x, y: y, z: z };
}

@codegen::noinline fn take_empty(_e: Empty, v: i32): i32 {
    return v + 7;
}

@codegen::noinline fn roundtrip_nested(o: Outer): Outer {
    return Outer {
        inner: Inner { a: o.inner.a + 1, b: o.inner.b + 2 },
        scale: o.scale * 2.0,
    };
}

@codegen::noinline fn abs_sum(a: i32, b: i64): i64 {
    let x: i32 = if (a < 0) { -a } else { a };
    let y: i64 = if (b < 0) { -b } else { b };
    return (x as i64) + y;
}

fn main(): i32 {
    // Discard 3-float and 4-float returns repeatedly to verify x87 stack stays balanced.
    var i: i32 = 0;
    while (i < 16) {
        discard make_vec3f(1.0, 2.0, 3.0);
        discard make_vec4f(1.0, 2.0, 3.0, 4.0);
        i = i + 1;
    }
    let v3 = make_vec3f(1.5, 2.5, 3.5);
    let v4 = make_vec4f(1.25, 2.25, 3.25, 4.25);
    let vd = make_vec3d(10.5, 20.5, 30.5);
    let e = take_empty(Empty {}, 35);
    let o = roundtrip_nested(Outer { inner: Inner { a: 10, b: 20 }, scale: 3.5 });
    let s = abs_sum(-13, -29);
    unsafe {
        discard printf(
            "v3=%.1f,%.1f,%.1f v4=%.2f,%.2f,%.2f,%.2f vd=%.1f,%.1f,%.1f e=%d o=%d,%d,%.1f s=%lld\n\0"
                .bytes()
                .as_ptr(),
            v3.x as f64,
            v3.y as f64,
            v3.z as f64,
            v4.x as f64,
            v4.y as f64,
            v4.z as f64,
            v4.w as f64,
            vd.x,
            vd.y,
            vd.z,
            e as c_int,
            o.inner.a as c_int,
            o.inner.b as c_int,
            o.scale,
            s as c_longlong,
        );
    }
    return 0;
}
"""


    class FastX64PerfTests(unittest.TestCase):
        def setUp(self):
            if WORK_ARG is not None:
                WORK_ARG.mkdir(parents=True, exist_ok=True)
                td = tempfile.TemporaryDirectory(prefix="perf_fast_x64-", dir=WORK_ARG)
            else:
                td = tempfile.TemporaryDirectory(prefix="perf_fast_x64-")
            self.addCleanup(td.cleanup)
            self.root = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )
            self.env.pop("CRUX_DAEMON", None)
            self.env.pop("AGNI_BACKEND", None)
            self.env.pop("CRUX_BACKEND", None)

        def build_and_run(self, label, flags, env_override=None, cache_dir=None, incremental=False):
            case_dir = self.root / label
            case_dir.mkdir(parents=True, exist_ok=True)
            src = case_dir / "main.agni"
            exe = case_dir / ("main.exe" if os.name == "nt" else "main")
            timings_path = case_dir / "timings.json"
            src.write_text(PARITY_SOURCE, encoding="utf-8")
            run_env = dict(self.env)
            if env_override:
                run_env.update(env_override)
            cmd = [
                str(COMPILER),
                "build",
                str(src),
                "-o",
                str(exe),
                "--cache-root",
                str(cache_dir or (case_dir / "cache")),
                "--timings",
                str(timings_path),
                *flags,
            ]
            if not incremental:
                cmd.append("--no-incremental")
            res = subprocess.run(cmd, cwd=case_dir, env=run_env, capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, f"{label} build failed:\n{res.stdout}\n{res.stderr}")
            timings = json.loads(timings_path.read_text(encoding="utf-8"))
            run = subprocess.run([str(exe)], env=run_env, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"{label} run failed:\n{run.stdout}\n{run.stderr}")
            return timings, run.stdout

        def test_backend_selection_and_runtime_parity(self):
            is_x64 = __import__("platform").machine().lower() in ("x86_64", "amd64")
            # 1. Default -O0 uses fast-x64 on x86_64 (LLVM on non-x86_64).
            t_default, out_default = self.build_and_run("default_o0", [])
            c_def = t_default["counters"]
            if is_x64:
                self.assertGreater(c_def["fast_cgus"], 0, f"default -O0 did not use fast_x64: {c_def}")
                self.assertEqual(c_def["llvm_cgus"], 0, f"default -O0 fell back to LLVM: {c_def}")
                self.assertFalse(t_default["llvm_loaded"], "default -O0 loaded LLVM unexpectedly")
            else:
                self.assertEqual(c_def["fast_cgus"], 0, f"non-x64 used fast_x64: {c_def}")
                self.assertGreater(c_def["llvm_cgus"], 0, f"non-x64 did not use LLVM: {c_def}")

            # 2. Explicit --backend=llvm forces LLVM.
            t_llvm_flag, out_llvm_flag = self.build_and_run("flag_llvm", ["--backend=llvm"])
            c_lf = t_llvm_flag["counters"]
            self.assertEqual(c_lf["fast_cgus"], 0, f"--backend=llvm used fast_x64: {c_lf}")
            self.assertGreater(c_lf["llvm_cgus"], 0, f"--backend=llvm did not use LLVM: {c_lf}")

            # 3. AGNI_BACKEND=llvm env override forces LLVM.
            t_llvm_env, out_llvm_env = self.build_and_run(
                "env_llvm", [], env_override={"AGNI_BACKEND": "llvm"}
            )
            c_le = t_llvm_env["counters"]
            self.assertEqual(c_le["fast_cgus"], 0, f"AGNI_BACKEND=llvm used fast_x64: {c_le}")
            self.assertGreater(c_le["llvm_cgus"], 0, f"AGNI_BACKEND=llvm did not use LLVM: {c_le}")

            # 4. --release uses LLVM.
            t_release, out_release = self.build_and_run("release_o2", ["--release"])
            c_rel = t_release["counters"]
            self.assertEqual(c_rel["fast_cgus"], 0, f"--release used fast_x64: {c_rel}")
            self.assertGreater(c_rel["llvm_cgus"], 0, f"--release did not use LLVM: {c_rel}")

            # 5. Runtime output matches LLVM 100%.
            expected = "v3=1.5,2.5,3.5 v4=1.25,2.25,3.25,4.25 vd=10.5,20.5,30.5 e=42 o=11,22,7.0 s=42\n"
            self.assertEqual(out_default, expected)
            self.assertEqual(out_llvm_flag, expected)
            self.assertEqual(out_llvm_env, expected)
            self.assertEqual(out_release, expected)

        def test_cache_isolation_fast_vs_llvm(self):
            is_x64 = __import__("platform").machine().lower() in ("x86_64", "amd64")
            shared_cache = self.root / "shared-cache"
            t_fast, out_fast = self.build_and_run("iso_fast", [], cache_dir=shared_cache, incremental=True)
            if is_x64:
                self.assertGreater(t_fast["counters"]["fast_cgus"], 0)
                self.assertEqual(t_fast["counters"]["llvm_cgus"], 0)
            else:
                self.assertEqual(t_fast["counters"]["fast_cgus"], 0)
                self.assertGreater(t_fast["counters"]["llvm_cgus"], 0)

            t_llvm, out_llvm = self.build_and_run(
                "iso_llvm", ["--backend=llvm"], cache_dir=shared_cache, incremental=True
            )
            self.assertEqual(t_llvm["counters"]["fast_cgus"], 0)
            self.assertGreater(t_llvm["counters"]["llvm_cgus"], 0)
            self.assertEqual(out_fast, out_llvm)

    return [("FastX64PerfTests", FastX64PerfTests)]


def _section_single_binary_test() -> list[tuple[str, type[unittest.TestCase]]]:
    """Perf Track 1: Single-binary `agni test` harness for standalone `tests/*.agni` programs.

Verifies:
1. Multi-file `tests/*.agni` project builds 1 `<pkg>-prog-bundle` executable instead of N.
2. Exit codes, stdout/stderr, panic isolation, `fn main()` / `fn main(): i32` / `pub fn main(): i32` /
   `fn main() fails ...`, and self-qualified `@mod::Ann` annotations behave identically to
   `--separate-test-bins`.
3. `--separate-test-bins` and `AGNI_SEPARATE_TEST_BINS=1` opt-outs build N separate binaries.
4. Ineligible files (e.g. `export C fn`) fall back transparently without breaking other tests.
5. Substring filter and `--exclude` work with bundled execution.
"""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    EXE_EXT = ".exe" if os.name == "nt" else ""


    def find_agni_bin() -> Path:
        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            return Path(env_bin)
        for rel in (
            f"build-release/agni{EXE_EXT}",
            f"build/agni{EXE_EXT}",
            f"build-debug/agni{EXE_EXT}",
        ):
            cand = ROOT / rel
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found; build build-release/agni or set AGNI_BIN")


    def write_project(base: Path, pkg_name: str, tests: dict[str, str]) -> Path:
        pkg = base / pkg_name
        (pkg / "src").mkdir(parents=True)
        (pkg / "tests").mkdir(parents=True)
        (pkg / "agni.toml").write_text(
            f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\n',
            encoding="utf-8",
        )
        (pkg / "src" / "lib.agni").write_text(
            "module main;\n\npub fn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n",
            encoding="utf-8",
        )
        for name, src in tests.items():
            (pkg / "tests" / name).write_text(src, encoding="utf-8")
        return pkg


    def run_agni_test(
        agni_bin: Path,
        pkg: Path,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.pop("AGNI_SEPARATE_TEST_BINS", None)
        env.pop("CRUX_SEPARATE_TEST_BINS", None)
        if extra_env:
            env.update(extra_env)
        cmd = [str(agni_bin), "test", "--test-jobs", "2"]
        if extra_args:
            cmd.extend(extra_args)
        return subprocess.run(
            cmd,
            cwd=str(pkg),
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )


    class SingleBinaryTestHarnessTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls) -> None:
            cls.agni = find_agni_bin()

        def test_bundles_multiple_programs_into_single_binary(self) -> None:
            tests = {
                "t_i32.agni": (
                    "module main;\n"
                    "import demo;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    '    discard io::println("hello-i32");\n'
                    "    if (demo::add(2, 3) != 5) { return 1; }\n"
                    "    return 0;\n"
                    "}\n"
                ),
                "t_void.agni": (
                    "module main;\n"
                    "import demo;\n"
                    "import std::io;\n"
                    "fn main() {\n"
                    '    discard io::println("hello-void");\n'
                    '    assert(demo::add(10, 20) == 30, "math");\n'
                    "}\n"
                ),
                "t_pub_ann.agni": (
                    "module self_mod_test;\n"
                    "import std::meta;\n"
                    '@meta::annotation("fn")\n'
                    "ref struct Tag { pub label: i32; }\n"
                    "@self_mod_test::Tag { label: 7 }\n"
                    "fn helper(): i32 { return 7; }\n"
                    "pub fn main(): i32 {\n"
                    "    if (helper() != 7) { return 2; }\n"
                    "    return 0;\n"
                    "}\n"
                ),
            }
            with tempfile.TemporaryDirectory() as tmp:
                pkg = write_project(Path(tmp), "demo", tests)
                res = run_agni_test(self.agni, pkg)
                self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
                self.assertIn("hello-i32", res.stdout)
                self.assertIn("hello-void", res.stdout)
                self.assertIn("program result: ok. 3 passed; 0 failed; 0 filtered out", res.stdout)

                tests_out = pkg / ".agni" / "build" / "dev" / "tests"
                exes = sorted(p.name for p in tests_out.glob(f"*{EXE_EXT}"))
                self.assertIn(f"demo-prog-bundle{EXE_EXT}", exes)
                for stem in ("t_i32", "t_void", "t_pub_ann"):
                    self.assertNotIn(f"{stem}{EXE_EXT}", exes)

        def test_exit_code_stderr_and_panic_isolation_match_separate_bins(self) -> None:
            tests = {
                "a_ok.agni": (
                    "module main;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    '    discard io::println("A_OUT");\n'
                    "    return 0;\n"
                    "}\n"
                ),
                "b_exit7.agni": (
                    "module main;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    '    discard io::eprintln("B_ERR");\n'
                    "    return 7;\n"
                    "}\n"
                ),
                "c_panic.agni": (
                    "module main;\n"
                    "fn main(): i32 {\n"
                    '    assert(false, "C_BOOM");\n'
                    "    return 0;\n"
                    "}\n"
                ),
                "d_ok_after_panic.agni": (
                    "module main;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    '    discard io::println("D_SURVIVED");\n'
                    "    return 0;\n"
                    "}\n"
                ),
            }
            with tempfile.TemporaryDirectory() as tmp:
                pkg_b = write_project(Path(tmp) / "bundled", "iso", tests)
                pkg_s = write_project(Path(tmp) / "separate", "iso", tests)

                res_b = run_agni_test(self.agni, pkg_b)
                res_s = run_agni_test(self.agni, pkg_s, extra_args=["--separate-test-bins"])

                # First failing program is b_exit7.agni with exit code 7.
                self.assertEqual(res_b.returncode, 7, f"bundled:\n{res_b.stdout}\n{res_b.stderr}")
                self.assertEqual(res_s.returncode, 7, f"separate:\n{res_s.stdout}\n{res_s.stderr}")

                for res in (res_b, res_s):
                    self.assertIn("A_OUT", res.stdout)
                    self.assertIn("D_SURVIVED", res.stdout)
                    self.assertIn("B_ERR", res.stderr)
                    self.assertIn("C_BOOM", res.stderr)
                    self.assertIn("program tests/a_ok.agni ... ok", res.stdout)
                    self.assertIn("program tests/b_exit7.agni ... FAILED (exit 7)", res.stdout)
                    self.assertIn("program tests/c_panic.agni ... FAILED", res.stdout)
                    self.assertIn("program tests/d_ok_after_panic.agni ... ok", res.stdout)
                    self.assertIn("2 passed; 2 failed; 0 filtered out", res.stdout)

        def test_opt_out_flag_and_env_build_separate_binaries(self) -> None:
            tests = {
                "one.agni": "module main;\nfn main(): i32 { return 0; }\n",
                "two.agni": "module main;\nfn main(): i32 { return 0; }\n",
            }
            with tempfile.TemporaryDirectory() as tmp:
                pkg_flag = write_project(Path(tmp) / "flag", "optout", tests)
                res_flag = run_agni_test(self.agni, pkg_flag, extra_args=["--separate-test-bins"])
                self.assertEqual(res_flag.returncode, 0, res_flag.stderr)
                exes_flag = {
                    p.name
                    for p in (pkg_flag / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
                }
                self.assertNotIn(f"optout-prog-bundle{EXE_EXT}", exes_flag)
                self.assertIn(f"one{EXE_EXT}", exes_flag)
                self.assertIn(f"two{EXE_EXT}", exes_flag)

                pkg_env = write_project(Path(tmp) / "env", "optout", tests)
                res_env = run_agni_test(
                    self.agni, pkg_env, extra_env={"AGNI_SEPARATE_TEST_BINS": "1"}
                )
                self.assertEqual(res_env.returncode, 0, res_env.stderr)
                exes_env = {
                    p.name
                    for p in (pkg_env / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
                }
                self.assertNotIn(f"optout-prog-bundle{EXE_EXT}", exes_env)
                self.assertIn(f"one{EXE_EXT}", exes_env)
                self.assertIn(f"two{EXE_EXT}", exes_env)

        def test_ineligible_export_c_falls_back_while_siblings_bundle(self) -> None:
            tests = {
                "e1.agni": "module main;\nfn main(): i32 { return 0; }\n",
                "e2.agni": "module main;\nfn main(): i32 { return 0; }\n",
                "exported.agni": (
                    "module main;\n"
                    "export C fn custom_test_symbol(): i32 { return 42; }\n"
                    "fn main(): i32 {\n"
                    "    if (custom_test_symbol() != 42) { return 1; }\n"
                    "    return 0;\n"
                    "}\n"
                ),
            }
            with tempfile.TemporaryDirectory() as tmp:
                pkg = write_project(Path(tmp), "mixed", tests)
                res = run_agni_test(self.agni, pkg)
                self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
                self.assertIn("program result: ok. 3 passed; 0 failed; 0 filtered out", res.stdout)
                exes = {
                    p.name for p in (pkg / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
                }
                self.assertIn(f"mixed-prog-bundle{EXE_EXT}", exes)
                self.assertIn(f"exported{EXE_EXT}", exes)
                self.assertNotIn(f"e1{EXE_EXT}", exes)
                self.assertNotIn(f"e2{EXE_EXT}", exes)

        def test_filter_and_exclude_work_with_bundle(self) -> None:
            tests = {
                "alpha_one.agni": "module main;\nfn main(): i32 { return 0; }\n",
                "alpha_two.agni": "module main;\nfn main(): i32 { return 0; }\n",
                "beta_skip.agni": "module main;\nfn main(): i32 { return 99; }\n",
            }
            with tempfile.TemporaryDirectory() as tmp:
                pkg = write_project(Path(tmp), "flt", tests)
                res = run_agni_test(self.agni, pkg, extra_args=["alpha"])
                self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
                self.assertIn("program result: ok. 2 passed; 0 failed; 1 filtered out", res.stdout)

    return [("SingleBinaryTestHarnessTests", SingleBinaryTestHarnessTests)]


def _section_daemon_ast() -> list[tuple[str, type[unittest.TestCase]]]:
    """L0.4-daemon tests: bounded C++ AST codec, live daemon AST reuse, invalidation, and corrupt fallback."""

    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import time
    import unittest


    CODEC_TEST_BIN = get_compiler().parent / ("agni-ast-codec-tests" + (".exe" if os.name == "nt" else ""))
    COMPILER_BIN = get_compiler()
    WORK_DIR = get_work_dir()


    def canonical_diag_payload(raw_stdout):
        data = json.loads(raw_stdout)
        diags = [
            (d.get("code"), d.get("severity"), Path(d["file"]).name if d.get("file") else None,
             d.get("line"), d.get("column"), d.get("message"))
            for d in data.get("diagnostics", [])
        ]
        return {"status": data.get("status"), "ok": data.get("ok"), "diagnostics": diags}


    class DaemonAstCodecTests(unittest.TestCase):
        def setUp(self):
            WORK_DIR.mkdir(parents=True, exist_ok=True)

        def test_cpp_ast_codec_and_daemon_cache_selftest(self):
            res = subprocess.run(
                [str(CODEC_TEST_BIN)],
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("AST_CODEC_SELFTEST: OK", res.stdout)

        def test_end_to_end_daemon_ast_reuse_invalidation_and_fallback(self):
            case_dir = WORK_DIR / f"e2e_{os.getpid()}_{time.monotonic_ns()}"
            if case_dir.exists():
                shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.addCleanup(lambda: shutil.rmtree(case_dir, ignore_errors=True))

            body_lines = []
            for idx in range(1, 101):
                body_lines.append(f"pub struct S_{idx} {{ pub x: i32; pub y: i32; }}")
                body_lines.append(
                    f"pub fn fn_{idx}(a: i32, b: i32): i32 {{ "
                    f"if (a > b) {{ return a + {idx}; }} return b - {idx}; }}"
                )
            mod_body = "\n".join(body_lines)

            (case_dir / "m1.agni").write_text(
                f"module m1;\n"
                f"pub enum Tag {{ Alpha, Beta {{ v: i32 }} }}\n"
                f"pub interface Eval {{ fn eval(): i32 {{ return 7; }} }}\n"
                f"pub struct OwnBox<linear T> {{ pub value: T; }}\n"
                f"OwnBox<T> impl not Copy;\n"
                f"{mod_body}\n",
                encoding="utf-8",
            )
            (case_dir / "m2.agni").write_text(
                f"module m2;\nimport m1;\n{mod_body}\n",
                encoding="utf-8",
            )
            (case_dir / "main1.agni").write_text(
                "module main1;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { return m1::fn_1(1, 2) + m2::fn_2(3, 4); }\n",
                encoding="utf-8",
            )
            (case_dir / "main2.agni").write_text(
                "module main2;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { let b = m1::OwnBox<i32> { value: 1 }; "
                "return m1::fn_3(5, 6) + m2::fn_4(7, 8) + b.value; }\n",
                encoding="utf-8",
            )
            (case_dir / "main3.agni").write_text(
                "module main3;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { return m1::fn_5(9, 10); }\n",
                encoding="utf-8",
            )
            (case_dir / "main4.agni").write_text(
                "module main4;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { return m1::fn_6(11, 12); }\n",
                encoding="utf-8",
            )
            (case_dir / "main5.agni").write_text(
                "module main5;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { return m1::fn_7(13, 14); }\n",
                encoding="utf-8",
            )

            base_env = dict(os.environ)
            base_env.pop("CRUX_DAEMON", None)
            base_env["AGNI_DAEMON"] = "1"
            base_env["AGNI_DAEMON_ID"] = f"l04-e2e-{os.getpid()}-{time.monotonic_ns()}"
            base_env["AGNI_DAEMON_IDLE_SECS"] = "30"
            base_env["AGNI_STD_CACHE"] = str(case_dir / "std-cache")
            base_env["AGNI_DAEMON_AST_TRACE"] = "1"

            cold_env = dict(base_env, AGNI_DAEMON="off")
            cold_env.pop("AGNI_DAEMON_AST_TRACE", None)

            def run_cli(*args, env=base_env):
                return subprocess.run(
                    [str(COMPILER_BIN), *args],
                    cwd=case_dir,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )

            try:
                # 1. Cold daemon request warms AST cache for imported modules m1 & m2.
                t1_path = case_dir / "t1.json"
                r1 = run_cli("check", str(case_dir / "main1.agni"), "--format", "json",
                             "--timings", str(t1_path))
                self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
                self.assertIn("daemon-ast store path=", r1.stderr)
                self.assertIn("m1.agni", r1.stderr)
                self.assertIn("m2.agni", r1.stderr)

                # 2. Unchanged warm request with different root misses WarmProgramCache and hits
                # decoded AST cache for both m1 and m2 in PrefetchPool.
                t2_path = case_dir / "t2.json"
                r2 = run_cli("check", str(case_dir / "main2.agni"), "--format", "json",
                             "--timings", str(t2_path))
                self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
                t2 = json.loads(t2_path.read_text(encoding="utf-8"))
                self.assertEqual(t2["counters"]["daemon_program_hit"], 0)
                self.assertIn("daemon-ast hit path=", r2.stderr)
                self.assertIn("m1.agni reuse_count=", r2.stderr)
                self.assertIn("m2.agni reuse_count=", r2.stderr)

                cold_r2 = run_cli("check", str(case_dir / "main2.agni"), "--format", "json", env=cold_env)
                self.assertEqual(cold_r2.returncode, r2.returncode)
                self.assertEqual(canonical_diag_payload(r2.stdout), canonical_diag_payload(cold_r2.stdout))

                # 3. Serial open() path (-j 1) also hits decoded AST cache cleanly.
                r3 = run_cli("check", "-j", "1", str(case_dir / "main3.agni"), "--format", "json")
                self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
                self.assertIn("daemon-ast hit path=", r3.stderr)
                self.assertIn("m1.agni reuse_count=", r3.stderr)

                # 4. Truncated & corrupted cached AST blobs fall back safely to fresh parse.
                trunc_env = dict(base_env, AGNI_DAEMON_AST_FAULT="truncate")
                r4 = run_cli("check", str(case_dir / "main4.agni"), "--format", "json", env=trunc_env)
                self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
                self.assertIn("daemon-ast corrupt-fallback path=", r4.stderr)
                self.assertNotIn("daemon-ast hit path=", r4.stderr)

                corrupt_env = dict(base_env, AGNI_DAEMON_AST_FAULT="corrupt")
                r5 = run_cli("check", "-j", "1", str(case_dir / "main5.agni"), "--format", "json",
                             env=corrupt_env)
                self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
                self.assertIn("daemon-ast corrupt-fallback path=", r5.stderr)
                self.assertNotIn("daemon-ast hit path=", r5.stderr)

                # 5. Editing m2.agni invalidates its cached AST and re-parses cleanly.
                (case_dir / "m2.agni").write_text(
                    f"module m2;\nimport m1;\npub fn fn_added(x: i32): i32 {{ return x + 99; }}\n"
                    f"{mod_body}\n",
                    encoding="utf-8",
                )
                (case_dir / "main6.agni").write_text(
                    "module main6;\nimport m1;\nimport m2;\n"
                    "fn main(): i32 { return m1::fn_1(1, 2) + m2::fn_added(3); }\n",
                    encoding="utf-8",
                )
                r6 = run_cli("check", str(case_dir / "main6.agni"), "--format", "json")
                self.assertEqual(r6.returncode, 0, r6.stdout + r6.stderr)
                self.assertIn("daemon-ast miss path=", r6.stderr)
                self.assertIn("m2.agni", r6.stderr)
                self.assertIn("daemon-ast store path=", r6.stderr)
                self.assertIn("m1.agni reuse_count=", r6.stderr)

                # 6. Edit causing a parse error in m1 invalidates cache & matches cold diagnostics.
                (case_dir / "m1.agni").write_text("module m1;\npub fn broken( { }\n", encoding="utf-8")
                (case_dir / "main7.agni").write_text(
                    "module main7;\nimport m1;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r7 = run_cli("check", str(case_dir / "main7.agni"), "--format", "json")
                cold_r7 = run_cli("check", str(case_dir / "main7.agni"), "--format", "json", env=cold_env)
                self.assertNotEqual(r7.returncode, 0)
                self.assertEqual(r7.returncode, cold_r7.returncode)
                self.assertEqual(canonical_diag_payload(r7.stdout), canonical_diag_payload(cold_r7.stdout))

                t1 = json.loads(t1_path.read_text(encoding="utf-8"))
                print(
                    f"DAEMON_AST_E2E: cold_load_ms={t1['milliseconds'].get('load_modules', 0):.4f} "
                    f"warm_ast_load_ms={t2['milliseconds'].get('load_modules', 0):.4f} "
                    f"warm_ast_prefetch_ms={t2['milliseconds'].get('load_modules.prefetch', 0):.4f}"
                )
            finally:
                run_cli("--daemon-stop")

    return [("DaemonAstCodecTests", DaemonAstCodecTests)]


def _section_comdat() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.0 tests: fast_x64 per-function COMDAT sections, /OPT:REF / --gc-sections, PE imports, and PDB lines."""

    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest


    COMPILER = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("agni.exe")
    WORK_ARG = get_work_dir()
    def find_llvm_tool(name):
        found = shutil.which(name)
        if found:
            return found
        candidate = COMPILER.parent / (name + (".exe" if os.name == "nt" else ""))
        if candidate.is_file():
            return str(candidate)
        llvm_bin = Path(r"C:\Program Files\LLVM\bin") / (name + (".exe" if os.name == "nt" else ""))
        if llvm_bin.is_file():
            return str(llvm_bin)
        return None


    class FastX64ComdatTests(unittest.TestCase):
        def setUp(self):
            if WORK_ARG is not None:
                WORK_ARG.mkdir(parents=True, exist_ok=True)
                td = tempfile.TemporaryDirectory(prefix="l5_0-", dir=WORK_ARG)
            else:
                td = tempfile.TemporaryDirectory(prefix="l5_0-")
            self.addCleanup(td.cleanup)
            self.root = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )
            self.env.pop("AGNI_DAEMON", None)

        def build_and_run(self, source_text, name, extra_args=()):
            src = self.root / f"{name}.agni"
            exe = self.root / (name + (".exe" if os.name == "nt" else ""))
            src.write_text(source_text, encoding="utf-8")
            res = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe), "--backend=fast",
                 "--cache-root", str(self.root / "cache"), "--no-incremental", *extra_args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            return exe, run

        def test_uuid_nil_size_and_zero_bcrypt_import(self):
            src = (
                "module main;\n"
                "import std::uuid::Uuid;\n"
                "fn main(): i32 {\n"
                "    let u = Uuid::nil();\n"
                "    return if (u.is_nil()) { 0 } else { 1 };\n"
                "}\n"
            )
            exe, run = self.build_and_run(src, "uuid_nil")
            self.assertEqual(run.returncode, 0, run.stderr)
            size = exe.stat().st_size
            self.assertLess(size, 250 * 1024, f"Uuid.nil() O0 exe too large: {size} bytes")
            if os.name == "nt":
                readobj = find_llvm_tool("llvm-readobj")
                self.assertIsNotNone(readobj, "llvm-readobj required on Windows")
                imp = subprocess.check_output([readobj, "--coff-imports", str(exe)], text=True)
                self.assertNotIn("bcrypt.dll", imp.lower(), imp)

        def test_dead_function_stripped_and_pdb_lines_valid(self):
            src = (
                "module main;\n"
                "@codegen::noinline fn dead_sibling_marker(x: i32): i32 {\n"
                "    let a = x + 11;\n"
                "    return a * 3;\n"
                "}\n"
                "@codegen::noinline fn live_leaf(x: i32): i32 {\n"
                "    return x + 1;\n"
                "}\n"
                "@codegen::noinline fn live_mid(x: i32): i32 {\n"
                "    return live_leaf(x) + 40;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    return live_mid(1) - 42;\n"
                "}\n"
            )
            map_file = self.root / "dbg.map"
            env_saved = self.env.copy()
            self.env["AGNI_INTERNAL_LINK_MAP"] = str(map_file)
            try:
                exe, run = self.build_and_run(src, "dbg_multi", ("--debug=lines",))
            finally:
                self.env = env_saved
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertNotIn("dead_sibling_marker", map_file.read_text(encoding="utf-8", errors="replace"))
            if os.name == "nt":
                pdb = exe.with_suffix(".pdb")
                self.assertTrue(pdb.is_file(), f"missing {pdb}")
                pdbutil = find_llvm_tool("llvm-pdbutil")
                self.assertIsNotNone(pdbutil, "llvm-pdbutil required on Windows")
                lines_out = subprocess.check_output([pdbutil, "dump", "-l", str(pdb)], text=True)
                syms_out = subprocess.check_output([pdbutil, "dump", "-symbols", str(pdb)], text=True)
                self.assertIn("dbg_multi.agni", lines_out)
                self.assertIn("live_leaf", syms_out)
                self.assertIn("live_mid", syms_out)
                self.assertNotIn("dead_sibling_marker", syms_out)
                for ln in ("7 ", "10 ", "13 "):
                    self.assertIn(ln, lines_out, lines_out)

    return [("FastX64ComdatTests", FastX64ComdatTests)]


def _section_link_demand() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.1b: Reachability-driven vendor/system link demand and @link::library security gates.

Usage:
  python -I tests/test_l5_1b_link_demand.py [<agni>] [<work_dir>]
"""
    import json
    import os
    import shutil
    import subprocess
    import sys
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""
    sys.path.insert(0, str(REPO / "scripts"))
    import vendor_c  # noqa: E402


    def find_agni(explicit=None):
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"agni{EXE}",
            REPO / "build" / f"agni{EXE}",
            REPO / "build" / "Release" / f"agni{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    def find_vendor_stage(agni):
        for cand in (
            agni.parent / "vendor-stage",
            REPO / "build-release" / "vendor-stage",
            Path("C:/repos/cairn/build-release/vendor-stage"),
        ):
            if (cand / "blake3" / "DEPS").is_file() and (cand / "zstd" / "DEPS").is_file():
                return cand
        return None


    def make_fake_vendor(root, work, name, c_body):
        folder = root / name
        folder.mkdir(parents=True, exist_ok=True)
        clang = vendor_c.find_tool(None, ["clang"])
        ar = vendor_c.find_tool(None, ["llvm-ar"])
        src = work / f"{name}_fake.c"
        obj = work / f"{name}_fake.o"
        archive = f"{name}-1.0.a"
        src.write_text(c_body, encoding="utf-8")
        subprocess.run([clang, "-c", str(src), "-o", str(obj)], check=True)
        subprocess.run([ar, "rcs", str(folder / archive), str(obj)], check=True)
        (folder / "ARCHIVES").write_text(archive + "\n", encoding="utf-8")
        (folder / "DEPS").write_text("", encoding="utf-8")
        (folder / "NOTICE.txt").write_text(f"{name} fake notice\n", encoding="utf-8")


    def run_agni(agni, args, env_extra=None, cwd=None):
        env = dict(os.environ)
        for key in ("AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT", "AGNI_INTERNAL_LINK_LINE"):
            env.pop(key, None)
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(agni), *args],
            capture_output=True,
            text=True,
            timeout=300,
            cwd=str(cwd) if cwd else None,
            env=env,
        )


    def main():
        agni = find_agni(sys.argv[1] if len(sys.argv) > 1 else None)
        work = get_work_dir() if len(sys.argv) > 2 else (REPO / "build-release" / "test-l5-1b")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)

        empty_vendor = work / "empty_vendor"
        empty_vendor.mkdir()

        # 1. Pure re-export facade (`std::sql::Uuid.nil()`) builds cleanly with ZERO vendor root and
        # produces zero vendor archives and zero THIRD_PARTY_NOTICES.txt, both cold and warm-cached.
        sqluuid_dir = work / "sqluuid"
        sqluuid_dir.mkdir()
        sqluuid_src = sqluuid_dir / "main.agni"
        sqluuid_src.write_text(
            "module app;\n"
            "import std::sql;\n"
            "fn main(): i32 {\n"
            "    let u = sql::Uuid::nil();\n"
            "    if (u.is_nil()) { return 0; }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        sqluuid_cache = work / "cache-sqluuid"
        for pass_name in ("cold", "warm"):
            exe = sqluuid_dir / f"sqluuid-{pass_name}{EXE}"
            link_file = sqluuid_dir / f"sqluuid-{pass_name}.link"
            res = run_agni(
                agni,
                ["build", str(sqluuid_src), "-o", str(exe), "--cache-root", str(sqluuid_cache)],
                env_extra={
                    "AGNI_INTERNAL_VENDOR_ROOT": str(empty_vendor),
                    "AGNI_INTERNAL_LINK_LINE": str(link_file),
                },
                cwd=sqluuid_dir,
            )
            assert res.returncode == 0, f"sqluuid {pass_name} failed:\n{res.stdout}\n{res.stderr}"
            if link_file.is_file():
                line_text = link_file.read_text(encoding="utf-8")
                for lib in ("sqlite", "aws-lc", "argon2", "zstd", "zlib-ng", "lz4", "ngtcp2", "nghttp2", "llhttp"):
                    assert lib not in line_text, f"sqluuid {pass_name} unexpectedly linked {lib}:\n{line_text}"
            notices = sqluuid_dir / f"{exe.name}.THIRD_PARTY_NOTICES.txt"
            assert not notices.exists(), f"sqluuid {pass_name} unexpectedly wrote {notices}"
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            assert ran.returncode == 0, f"sqluuid {pass_name} exit={ran.returncode}"
        print("ok   1. sqluuid builds & runs with empty vendor root, 0 archives, 0 notices (cold+warm)")

        # 2. Unreached std::sys::vendor::blake3 function in dead helper triggers NO vendor demand;
        # reached blake3 extern fails cleanly with E9002 when vendor root is missing.
        dead_sql = work / "dead_b3.agni"
        dead_sql.write_text(
            "module dead_b3;\n"
            "import std::sys::vendor::blake3;\n"
            "fn never_called(): bool {\n"
            "    unsafe { return blake3::blake3_version() != null; }\n"
            "}\n"
            "fn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        dead_exe = work / f"dead_b3{EXE}"
        dead_line = work / "dead_b3.link"
        res = run_agni(
            agni,
            ["build", str(dead_sql), "-o", str(dead_exe), "--cache-root", str(work / "cache-dead-b3")],
            env_extra={
                "AGNI_INTERNAL_VENDOR_ROOT": str(empty_vendor),
                "AGNI_INTERNAL_LINK_LINE": str(dead_line),
            },
            cwd=work,
        )
        assert res.returncode == 0, f"dead b3 helper failed:\n{res.stdout}\n{res.stderr}"
        assert "blake3" not in dead_line.read_text(encoding="utf-8")
        assert not (work / f"{dead_exe.name}.THIRD_PARTY_NOTICES.txt").exists()

        live_sql = work / "live_b3.agni"
        live_sql.write_text(
            "module live_b3;\n"
            "import std::sys::vendor::blake3;\n"
            "fn main(): i32 {\n"
            "    unsafe {\n"
            "        if (blake3::blake3_version() != null) { return 0; }\n"
            "    }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        res_missing = run_agni(
            agni,
            ["build", str(live_sql), "-o", str(work / f"live_b3_missing{EXE}"),
             "--cache-root", str(work / "cache-live-b3-missing")],
            env_extra={"AGNI_INTERNAL_VENDOR_ROOT": str(empty_vendor)},
            cwd=work,
        )
        assert res_missing.returncode != 0, "expected missing blake3 vendor lib to fail"
        combined = res_missing.stdout + res_missing.stderr
        assert "E9002" in combined and "blake3" in combined, combined
        print("ok   2. dead vendor extern skipped; live missing vendor extern fails E9002")

        # 3. Real vendor archive demand: reached blake3 + reached zstd pull exact archives + notices.
        vendor_stage = find_vendor_stage(agni)
        if vendor_stage is not None:
            live_exe = work / f"live_b3{EXE}"
            live_line = work / "live_b3.link"
            live_cache = work / "cache-live-b3"
            for pass_name in ("cold", "warm"):
                res_ok = run_agni(
                    agni,
                    ["build", str(live_sql), "-o", str(live_exe), "--cache-root", str(live_cache)],
                    env_extra={
                        "AGNI_INTERNAL_VENDOR_ROOT": str(vendor_stage),
                        "AGNI_INTERNAL_LINK_LINE": str(live_line),
                    },
                    cwd=work,
                )
                assert res_ok.returncode == 0, f"live blake3 {pass_name} failed:\n{res_ok.stdout}\n{res_ok.stderr}"
                if pass_name == "cold":
                    line_text = live_line.read_text(encoding="utf-8")
                    assert "blake3-" in line_text and "zstd-" not in line_text, line_text
                notices = work / f"{live_exe.name}.THIRD_PARTY_NOTICES.txt"
                assert notices.is_file() and "==== blake3 ====" in notices.read_text(encoding="utf-8")
                ran = subprocess.run([str(live_exe)], capture_output=True, text=True, timeout=60)
                assert ran.returncode == 0, f"live blake3 run {pass_name} exit={ran.returncode}"

            live_zstd = work / "live_zstd.agni"
            live_zstd.write_text(
                "module live_zstd;\n"
                "import std::sys::vendor::zstd;\n"
                "fn main(): i32 {\n"
                "    unsafe {\n"
                "        if (zstd::ZSTD_versionNumber() > 0) { return 0; }\n"
                "    }\n"
                "    return 1;\n"
                "}\n",
                encoding="utf-8",
            )
            zstd_exe = work / f"live_zstd{EXE}"
            zstd_line = work / "live_zstd.link"
            res_z = run_agni(
                agni,
                ["build", str(live_zstd), "-o", str(zstd_exe), "--cache-root", str(work / "cache-live-zstd")],
                env_extra={
                    "AGNI_INTERNAL_VENDOR_ROOT": str(vendor_stage),
                    "AGNI_INTERNAL_LINK_LINE": str(zstd_line),
                },
                cwd=work,
            )
            assert res_z.returncode == 0, res_z.stdout + res_z.stderr
            zline = zstd_line.read_text(encoding="utf-8")
            assert "zstd-" in zline and "blake3-" not in zline, zline
            print("ok   3. reached blake3/zstd externs link exact archives & notices (cold+warm)")
        else:
            print("skip 3. vendor-stage not found locally; skipping real-archive check")

        # 4. System library demand from reached extern C fn & extern C let (and pruning of dead externs).
        dead_and_live_sys = work / "sys_demand.agni"
        dead_and_live_sys.write_text(
            "module sys_demand;\n"
            '@link::library("nonexistent_dead_sys_lib")\n'
            "extern C fn dead_fn(): c_int;\n"
            '@link::library("nonexistent_dead_global_lib")\n'
            "extern C let dead_glob: c_int;\n"
            + (
                '@link::library("ws2_32")\n'
                '@link::name("WSAGetLastError")\n'
                "extern C fn live_ws_err(): c_int;\n"
                "fn main(): i32 { unsafe { discard live_ws_err(); } return 0; }\n"
                if os.name == "nt"
                else
                '@link::library("m")\n'
                "extern C fn sqrt(x: f64): f64;\n"
                "fn main(): i32 { unsafe { if (sqrt(4.0) == 2.0) { return 0; } } return 1; }\n"
            ),
            encoding="utf-8",
        )
        sys_exe = work / f"sys_demand{EXE}"
        sys_line = work / "sys_demand.link"
        res_sys = run_agni(
            agni,
            ["build", str(dead_and_live_sys), "-o", str(sys_exe), "--cache-root", str(work / "cache-sys")],
            env_extra={"AGNI_INTERNAL_LINK_LINE": str(sys_line)},
            cwd=work,
        )
        assert res_sys.returncode == 0, res_sys.stdout + res_sys.stderr
        sline = sys_line.read_text(encoding="utf-8")
        assert "nonexistent_dead_sys_lib" not in sline and "nonexistent_dead_global_lib" not in sline, sline
        expected_arg = "ws2_32.lib" if os.name == "nt" else "-lm"
        assert expected_arg in sline, f"expected {expected_arg} in:\n{sline}"
        assert subprocess.run([str(sys_exe)], timeout=60).returncode == 0

        # Fake vendor lib linked via reached extern C let + reached extern C fn.
        fake_vroot = work / "fake_vendor"
        make_fake_vendor(
            fake_vroot,
            work,
            "customglob",
            "int l51b_global_val = 42;\nint l51b_get_val(void) { return l51b_global_val; }\n",
        )
        glob_cx = work / "glob_demand.agni"
        glob_cx.write_text(
            "module glob_demand;\n"
            '@link::library("customglob")\n'
            "extern C let l51b_global_val: c_int;\n"
            "fn main(): i32 { unsafe { if (l51b_global_val == 42) { return 0; } } return 1; }\n",
            encoding="utf-8",
        )
        glob_exe = work / f"glob_demand{EXE}"
        glob_line = work / "glob_demand.link"
        res_glob = run_agni(
            agni,
            ["build", str(glob_cx), "-o", str(glob_exe), "--cache-root", str(work / "cache-glob")],
            env_extra={
                "AGNI_INTERNAL_VENDOR_ROOT": str(fake_vroot),
                "AGNI_INTERNAL_LINK_LINE": str(glob_line),
            },
            cwd=work,
        )
        assert res_glob.returncode == 0, res_glob.stdout + res_glob.stderr
        assert "customglob-1.0.a" in glob_line.read_text(encoding="utf-8")
        assert subprocess.run([str(glob_exe)], timeout=60).returncode == 0
        print("ok   4. system library + extern C let vendor demand & dead extern pruning")

        # 5. Security gates: invalid charsets, flags, traversal, overlong, wrong targets, excessive count.
        bad_cases = [
            ("flag_dash", '@link::library("-lfoo")\nextern C fn ext(): c_int;'),
            ("flag_double_dash", '@link::library("--export-dynamic")\nextern C fn ext(): c_int;'),
            ("flag_slash", '@link::library("/LIBPATH:c")\nextern C fn ext(): c_int;'),
            ("traversal_dotdot_slash", '@link::library("../evil")\nextern C fn ext(): c_int;'),
            ("traversal_mid_dotdot", '@link::library("a..b")\nextern C fn ext(): c_int;'),
            ("leading_dot", '@link::library(".hidden")\nextern C fn ext(): c_int;'),
            ("trailing_dot", '@link::library("trailing.")\nextern C fn ext(): c_int;'),
            ("path_sep", '@link::library("dir/lib")\nextern C fn ext(): c_int;'),
            ("backslash", '@link::library("dir\\\\lib")\nextern C fn ext(): c_int;'),
            ("empty_name", '@link::library("")\nextern C fn ext(): c_int;'),
            ("whitespace", '@link::library("foo bar")\nextern C fn ext(): c_int;'),
            ("colon", '@link::library("windows:ws2_32")\nextern C fn ext(): c_int;'),
            ("plus_disallowed", '@link::library("std++")\nextern C fn ext(): c_int;'),
            ("overlong_129", f'@link::library("{"a" * 129}")\nextern C fn ext(): c_int;'),
            ("non_extern_fn", '@link::library("m")\nfn helper() {}'),
            ("export_c_fn", '@link::library("m")\nexport C fn cb(): c_int { return 0; }'),
            ("non_extern_let", '@link::library("m")\nlet G: i32 = 1;'),
        ]
        for idx, (label, decl) in enumerate(bad_cases):
            bad_file = work / f"sec_{label}.agni"
            bad_file.write_text(f"module sec_{idx};\n{decl}\nfn main() {{}}\n", encoding="utf-8")
            for cmd in ("check", "build"):
                args = [cmd, str(bad_file), "--format", "json"]
                if cmd == "build":
                    args.extend(["-o", str(work / f"sec_{label}{EXE}"), "--cache-root", str(work / f"cache-sec-{label}")])
                r = run_agni(agni, args, cwd=work)
                assert r.returncode != 0, f"{label} ({cmd}) unexpectedly succeeded"
                data = json.loads(r.stdout)
                codes = {d["code"] for d in data.get("diagnostics", [])}
                assert "E0801" in codes or "E0901" in codes, f"{label} ({cmd}) diagnostics={data}"

        # Boundary pass: length 128 valid name + 260 externs sharing 1 name pass `check`.
        ok_boundary = work / "sec_ok_128_and_shared.agni"
        shared_decls = "\n".join(
            f'@link::library("{"a" * 128}")\nextern C fn s_{i}(): c_int;' for i in range(260)
        )
        ok_boundary.write_text(f"module sec_ok;\n{shared_decls}\nfn main() {{}}\n", encoding="utf-8")
        r_ok = run_agni(agni, ["check", str(ok_boundary)], cwd=work)
        assert r_ok.returncode == 0, f"valid 128-char / 260 shared externs failed check:\n{r_ok.stdout}\n{r_ok.stderr}"

        # Reject >256 distinct libraries in one attribute, across one module, and across 2 modules.
        attr_257 = ", ".join(f'"lib_{i}"' for i in range(257))
        f_attr_257 = work / "sec_attr_257.agni"
        f_attr_257.write_text(
            f"module sec_attr_257;\n@link::library({attr_257})\nextern C fn f(): c_int;\nfn main() {{}}\n",
            encoding="utf-8",
        )
        r_attr_257 = run_agni(agni, ["check", str(f_attr_257), "--format", "json"], cwd=work)
        assert r_attr_257.returncode != 0
        assert "E0802" in {d["code"] for d in json.loads(r_attr_257.stdout)["diagnostics"]}

        mod_257 = "\n".join(f'@link::library("lib_{i}")\nextern C fn f_{i}(): c_int;' for i in range(257))
        f_mod_257 = work / "sec_mod_257.agni"
        f_mod_257.write_text(f"module sec_mod_257;\n{mod_257}\nfn main() {{}}\n", encoding="utf-8")
        r_mod_257 = run_agni(agni, ["check", str(f_mod_257), "--format", "json"], cwd=work)
        assert r_mod_257.returncode != 0
        assert "E0801" in {d["code"] for d in json.loads(r_mod_257.stdout)["diagnostics"]}

        prog_dir = work / "sec_prog_257"
        prog_dir.mkdir()
        dep_decls = "\n".join(f'@link::library("dep_{i}")\npub extern C fn d_{i}(): c_int;' for i in range(200))
        (prog_dir / "dep.agni").write_text(f"module dep;\n{dep_decls}\n", encoding="utf-8")
        main_decls = "\n".join(f'@link::library("app_{i}")\nextern C fn a_{i}(): c_int;' for i in range(57))
        (prog_dir / "main.agni").write_text(
            f"module app;\nimport dep;\n{main_decls}\nfn main() {{}}\n", encoding="utf-8"
        )
        r_prog_257 = run_agni(agni, ["check", str(prog_dir / "main.agni"), "--format", "json"], cwd=prog_dir)
        assert r_prog_257.returncode != 0
        assert "E0801" in {d["code"] for d in json.loads(r_prog_257.stdout)["diagnostics"]}
        print("ok   5. security gates reject invalid charsets/flags/traversal/targets/>256 libs")

        shutil.rmtree(work, ignore_errors=True)
        print("test_l5_1b_link_demand: ok")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_link_demand(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['link_demand', str(get_compiler()), str(get_work_dir() / 'link_demand')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("LinkDemandTests", _WrappedScriptTests)]


def _section_backend_matrix() -> list[tuple[str, type[unittest.TestCase]]]:
    """L9.3 / N12 backend safety-check & cleanup matrix across fast_x64, LLVM -O0, and LLVM -O2."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    COMPILER = get_compiler()
    WORK_ARG = get_work_dir()


    RUNTIME_INPUT_HELPER = """
extern C fn getenv(name: const u8*): (const u8*)?;

@codegen::noinline fn runtime_bad(): bool {
    unsafe {
        let ptr = getenv("L93_BAD\\0".bytes().as_ptr());
        if let p = ptr {
            return *p == 49;
        }
        return false;
    }
}
"""

    PROBE_SOURCES = {
        "bounds_check": f"""module main;
    {RUNTIME_INPUT_HELPER}
    @codegen::noinline fn read_at(xs: Slice<i32>, idx: usize): i32 {{
        return xs[idx];
    }}
    fn main(): i32 {{
        let arr: i32[4] = [10, 20, 30, 40];
        let idx: usize = if (runtime_bad()) {{ 4 }} else {{ 1 }};
        let v = read_at(&arr[0..4], idx);
        return if (v == 20) {{ 0 }} else {{ 1 }};
    }}
    """,
        "integer_overflow": f"""module main;
    {RUNTIME_INPUT_HELPER}
    @codegen::noinline fn add_checked(a: i32, b: i32): i32 {{
        return a + b;
    }}
    fn main(): i32 {{
        let a: i32 = if (runtime_bad()) {{ 2147483640 }} else {{ 10 }};
        let b: i32 = 20;
        let sum = add_checked(a, b);
        return if (sum == 30) {{ 0 }} else {{ 1 }};
    }}
    """,
        "shift_overflow": f"""module main;
    {RUNTIME_INPUT_HELPER}
    @codegen::noinline fn shl_checked(x: u32, sh: u32): u32 {{
        return x << sh;
    }}
    fn main(): i32 {{
        let sh: u32 = if (runtime_bad()) {{ 32 }} else {{ 3 }};
        let v = shl_checked(1, sh);
        return if (v == 8) {{ 0 }} else {{ 1 }};
    }}
    """,
        "misaligned_access": f"""module main;
    {RUNTIME_INPUT_HELPER}
    @codegen::noinline fn read_u32_unaligned(p: const u32*): u32 {{
        unsafe {{
            return p.read();
        }}
    }}
    fn main(): i32 {{
        let words: u32[2] = [1, 2];
        let off: usize = if (runtime_bad()) {{ 1 }} else {{ 0 }};
        var v: u32 = 0;
        unsafe {{
            let addr = (&raw words[0]).cast<u8>().add(off).cast<u32>();
            v = read_u32_unaligned(addr);
        }}
        discard v;
        return 0;
    }}
    """,
        "destructor_cleanup": f"""module main;
    {RUNTIME_INPUT_HELPER}
    extern C fn putchar(ch: c_int): c_int;

    struct TraceErr {{ tag: i32; }}

    struct Tracer {{
        id: i32;
    }}
    drop fn Tracer(self: &mut Tracer) {{
        unsafe {{ discard putchar((48 + self.id) as c_int); }}
    }}

    @codegen::noinline fn may_fail(fail_early: bool): i32 fails TraceErr {{
        let a = Tracer {{ id: 1 }};
        let b = Tracer {{ id: 2 }};
        if (fail_early) {{
            let c = Tracer {{ id: 3 }};
            discard c.id;
            return err(TraceErr {{ tag: 9 }});
        }}
        return ok(a.id + b.id);
    }}

    fn run_case(fail_early: bool): i32 fails TraceErr {{
        let outer = Tracer {{ id: 9 }};
        let r = try may_fail(fail_early);
        return ok(r + outer.id);
    }}

    fn main(): i32 {{
        match (run_case(runtime_bad())) {{
            ok(v) => {{ discard v; }},
            err(e) => {{ discard e.tag; }},
        }}
        unsafe {{ discard putchar(10); }}
        return 0;
    }}
    """,
    }


    class BackendSafetyMatrixTests(unittest.TestCase):
        def setUp(self):
            if WORK_ARG is not None:
                WORK_ARG.mkdir(parents=True, exist_ok=True)
                td = tempfile.TemporaryDirectory(prefix="l9_3-", dir=WORK_ARG)
            else:
                td = tempfile.TemporaryDirectory(prefix="l9_3-")
            self.addCleanup(td.cleanup)
            self.root = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )
            self.env.pop("CRUX_DAEMON", None)

        def build_cell(self, probe_name, backend_label, flags, expect_fast):
            case_dir = self.root / f"{probe_name}_{backend_label}"
            case_dir.mkdir(parents=True, exist_ok=True)
            src = case_dir / "main.agni"
            exe = case_dir / ("main.exe" if os.name == "nt" else "main")
            timings_path = case_dir / "timings.json"
            src.write_text(PROBE_SOURCES[probe_name], encoding="utf-8")
            cmd = [
                str(COMPILER),
                "build",
                str(src),
                "-o",
                str(exe),
                "--cache-root",
                str(case_dir / "cache"),
                "--no-incremental",
                "--timings",
                str(timings_path),
                *flags,
            ]
            res = subprocess.run(cmd, cwd=case_dir, env=self.env, capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, f"{probe_name}/{backend_label} build failed:\n{res.stdout}\n{res.stderr}")
            timings = json.loads(timings_path.read_text(encoding="utf-8"))
            counters = timings["counters"]
            if expect_fast:
                self.assertGreater(counters["fast_cgus"], 0, f"{probe_name}/{backend_label}: silent fallback from fast_x64! {counters}")
                self.assertEqual(counters["llvm_cgus"], 0, f"{probe_name}/{backend_label}: fast_x64 fell back to LLVM! {counters}")
                self.assertFalse(timings["llvm_loaded"], f"{probe_name}/{backend_label}: LLVM loaded unexpectedly")
                actual_backend = "fast_x64"
            else:
                self.assertGreater(counters["llvm_cgus"], 0, f"{probe_name}/{backend_label}: expected LLVM cgus! {counters}")
                self.assertEqual(counters["fast_cgus"], 0, f"{probe_name}/{backend_label}: unexpected fast_x64 cgus! {counters}")
                actual_backend = "llvm"
            return exe, actual_backend, counters

        def run_binary(self, exe, bad):
            run_env = dict(self.env, L93_BAD="1" if bad else "0")
            return subprocess.run([str(exe)], env=run_env, capture_output=True, text=True, timeout=30)

        def test_n12_backend_safety_and_cleanup_matrix(self):
            is_x64 = __import__("platform").machine().lower() in ("x86_64", "amd64")
            backends = [
                ("llvm_debug", ["--backend=llvm", "--opt-level=0"], False),
                ("llvm_opt", ["--backend=llvm", "--release"], False),
            ]
            if is_x64:
                backends.insert(0, ("fast_x64", ["--backend=fast", "--opt-level=0"], True))
            matrix_report = []

            # 1. Safe-language checks MUST trigger in all 3 backends (N12: no checks lost in -O2).
            safe_panic_specs = [
                ("bounds_check", "P0006"),
                ("integer_overflow", "P0001"),
                ("shift_overflow", "P0003"),
            ]
            for probe_name, panic_prefix in safe_panic_specs:
                for backend_label, flags, expect_fast in backends:
                    exe, actual_backend, counters = self.build_cell(probe_name, backend_label, flags, expect_fast)
                    ok_run = self.run_binary(exe, bad=False)
                    self.assertEqual(ok_run.returncode, 0, f"{probe_name}/{backend_label} ok path failed: {ok_run.stderr}")
                    bad_run = self.run_binary(exe, bad=True)
                    self.assertNotEqual(bad_run.returncode, 0, f"{probe_name}/{backend_label} missed panic {panic_prefix}")
                    self.assertIn(panic_prefix, bad_run.stderr, f"{probe_name}/{backend_label}: {bad_run.stderr}")
                    matrix_report.append({
                        "probe": probe_name,
                        "cell": backend_label,
                        "actual_backend": actual_backend,
                        "fast_cgus": counters["fast_cgus"],
                        "llvm_cgus": counters["llvm_cgus"],
                        "status": f"PASS ({panic_prefix})",
                    })

            # 2. Misaligned pointer access check (P0008.alignment): enforced on fast_x64, LLVM -O0,
            # and LLVM -O2 with explicit `--unsafe-checks=on` (no silent check drop when enabled).
            misalign_backends = [
                ("llvm_debug", ["--backend=llvm", "--opt-level=0"], False),
                ("llvm_opt_unsafe_on", ["--backend=llvm", "--release", "--unsafe-checks=on"], False),
            ]
            if is_x64:
                misalign_backends.insert(0, ("fast_x64", ["--backend=fast", "--opt-level=0"], True))
            for backend_label, flags, expect_fast in misalign_backends:
                exe, actual_backend, counters = self.build_cell("misaligned_access", backend_label, flags, expect_fast)
                ok_run = self.run_binary(exe, bad=False)
                self.assertEqual(ok_run.returncode, 0, f"misaligned_access/{backend_label} ok failed: {ok_run.stderr}")
                bad_run = self.run_binary(exe, bad=True)
                self.assertNotEqual(bad_run.returncode, 0, f"misaligned_access/{backend_label} missed P0008")
                self.assertIn("P0008", bad_run.stderr, bad_run.stderr)
                self.assertIn("alignment", bad_run.stderr, bad_run.stderr)
                matrix_report.append({
                    "probe": "misaligned_access",
                    "cell": backend_label,
                    "actual_backend": actual_backend,
                    "fast_cgus": counters["fast_cgus"],
                    "llvm_cgus": counters["llvm_cgus"],
                    "status": "PASS (P0008.alignment)",
                })

            # 3. Destructor cleanup trace parity (normal LIFO drop + early error-return drop).
            cleanup_traces = {}
            for backend_label, flags, expect_fast in backends:
                exe, actual_backend, counters = self.build_cell("destructor_cleanup", backend_label, flags, expect_fast)
                normal = self.run_binary(exe, bad=False)
                early = self.run_binary(exe, bad=True)
                self.assertEqual(normal.returncode, 0, normal.stderr)
                self.assertEqual(early.returncode, 0, early.stderr)
                # may_fail(false): drops b(2), a(1), then outer(9) -> "219"
                self.assertEqual(normal.stdout.strip(), "219", f"{backend_label} normal drop: {normal.stdout!r}")
                # may_fail(true): drops c(3), b(2), a(1), then outer(9) on early return -> "3219"
                self.assertEqual(early.stdout.strip(), "3219", f"{backend_label} error-path drop: {early.stdout!r}")
                cleanup_traces[backend_label] = (normal.stdout.strip(), early.stdout.strip())
                matrix_report.append({
                    "probe": "destructor_cleanup",
                    "cell": backend_label,
                    "actual_backend": actual_backend,
                    "fast_cgus": counters["fast_cgus"],
                    "llvm_cgus": counters["llvm_cgus"],
                    "status": f"PASS (normal={normal.stdout.strip()},err={early.stdout.strip()})",
                })

            self.assertEqual(len(set(cleanup_traces.values())), 1, cleanup_traces)
            print("L93_BACKEND_MATRIX:", json.dumps(matrix_report))

    return [("BackendSafetyMatrixTests", BackendSafetyMatrixTests)]


def _section_specialization_plan() -> list[tuple[str, type[unittest.TestCase]]]:
    """Pin generic destructor closure, placement and deterministic worker output."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile


    SOURCE = """module main;
struct Marker {}
struct Holder<T> { item: T; n: i32; }
drop fn Holder(self: &mut Self) { new Marker {}; }
fn leaf<T>(x: T): i32 { let b = Holder<T> { item: move x, n: 6 }; return b.n; }
fn relay<T>(x: T): i32 { return leaf(move x) + 1; }
fn dead<T>(x: T): i32 { return leaf(move x); }
fn main(): i32 {
    let a: u8 = 9;
    let b: u16 = 10;
    return relay(a) + relay(b) + relay(a) + 21;
}
"""


    def build(executable, root, name, jobs, placement):
        cache = root / name
        report = root / f"{name}.json"
        output = root / (name + ".exe" if os.name == "nt" else name + ".out")
        env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off",
                   AGNI_INTERNAL_PARTITION_MEMO="off", AGNI_INTERNAL_INSTANCES=placement,
                   AGNI_INTERNAL_INSTANCE_VERDICT_REPORT=str(report),
                   AGNI_INSTANCE_VERDICT_CACHE=str(root / "verdict"))
        subprocess.run([executable, "build", root / "main.agni", "--cache-root", cache,
                        "-o", output, "-j", str(jobs)], env=env, check=True, timeout=120)
        run = subprocess.run([output], capture_output=True, timeout=20)
        if (run.returncode, run.stdout, run.stderr) != (42, b"", b""):
            raise AssertionError((name, run.returncode, run.stdout, run.stderr))
        verdict = json.loads(report.read_text(encoding="utf-8"))
        expected = {
            f"agni_fn_main${fn}(N{len(arg)}:{arg})"
            for fn in ("relay", "leaf", "$drop.Holder")
            for arg in ("u8", "u16")
        }
        if set(verdict["instances"]) != expected or verdict["total_instances"] != len(expected):
            raise AssertionError((name, verdict))
        label = "new" if name == "serial" else "reused"
        if verdict[label] != len(expected) or set(verdict["instances"].values()) != {label}:
            raise AssertionError((name, verdict))
        metadata, = cache.rglob("metadata.json")
        units = json.loads(metadata.read_text(encoding="utf-8"))["cgus"]
        names = ["main", "<instances>"] if placement == "owned" else ["main"]
        if [unit["name"] for unit in units] != names:
            raise AssertionError((name, units))
        return list(verdict["instances"]), [(unit["key"], unit["digest"]) for unit in units]


    def main(executable):
        with tempfile.TemporaryDirectory(prefix="agni-specialization-") as directory:
            root = Path(directory)
            (root / "main.agni").write_text(SOURCE, encoding="utf-8")
            serial = build(executable, root, "serial", 1, "owned")
            parallel = build(executable, root, "parallel", 2, "owned")
            if serial != parallel:
                raise AssertionError((serial, parallel))
            build(executable, root, "copies", 2, "copies")

    class _WrappedScriptTests(unittest.TestCase):
        def test_specialization_plan(self) -> None:
            rc = main(get_compiler())
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("SpecializationPlanTests", _WrappedScriptTests)]


def _section_release_closure_inline() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tooling Item 10: --release inlines closure-specialized generic functions without
@codegen::inline or --lto=full, and `agni build --help` lists --lto=off|full.

Usage:
  python -IB tests/test_release_closure_inline.py [<agni>] [<work_dir>]
"""
    import json
    import os
    import re
    import shutil
    import subprocess
    import sys
    import tempfile
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""

    SOURCE = """\
module main;

fn for_each_step<F: FnMut(i32)>(limit: i32, stride: i32, var f: F) {
    // Deliberately exceed m_RootCalleeMaxBytes (192 bytes) without @codegen::inline.
    var index: i32 = 0;
    var adjusted: i32 = 0;
    while (index < limit) {
        adjusted = index;
        if (stride > 1) {
            adjusted = adjusted + (index % stride);
        }
        if (adjusted >= 0) {
            f(adjusted);
        }
        index = index + 1;
    }
}

fn main(): i32 {
    var total: i32 = 0;
    var step = fn(value: i32) {
        total = total + value;
    };
    for_each_step(16, 3, move step);
    // sum(i + (i % 3) for i in range(16)) = 120 + 15 = 135
    if (total != 135) {
        return 1;
    }
    return 0;
}
"""


    def find_agni(explicit=None):
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"agni{EXE}",
            REPO / "build" / f"agni{EXE}",
            REPO / "build" / "Release" / f"agni{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    def find_clang(agni):
        env_clang = os.environ.get("AGNI_CLANG")
        if env_clang:
            resolved = shutil.which(env_clang) or (env_clang if Path(env_clang).is_file() else None)
            if resolved:
                return resolved
        cache = agni.parent / "CMakeCache.txt"
        if cache.is_file():
            for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith(("AGNI_CLANG:", "AGNI_CLANG=")) and "=" in line:
                    val = line.split("=", 1)[1].strip()
                    if val and Path(val).is_file():
                        return val
                    break
        for name in ("clang-23.exe", "clang-23", "clang.exe", "clang"):
            hit = shutil.which(name)
            if hit:
                return hit
        for tool_dir in (
            agni.parent,
            Path("C:/Program Files/LLVM/bin"),
            Path("C:/LLVM/bin"),
            Path("/usr/bin"),
        ):
            for name in (f"clang-23{EXE}", f"clang{EXE}"):
                cand = tool_dir / name
                if cand.is_file():
                    return str(cand)
        return None


    def run_cmd(cmd, cwd, env=None):
        merged_env = os.environ.copy()
        merged_env["AGNI_STD_CACHE"] = "off"
        merged_env["AGNI_DAEMON"] = "0"
        if env:
            merged_env.update(env)
        return subprocess.run(
            [str(x) for x in cmd],
            cwd=str(cwd),
            env=merged_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )


    def function_body(ir, name):
        pattern = re.compile(
            r'^define [^\n]*@(?:"' + re.escape(name) + r'"|' + re.escape(name) + r')\([^\n]*\)[^{\n]*\{',
            re.M,
        )
        match = pattern.search(ir)
        if not match:
            return None
        rest = ir[match.start():]
        end = rest.find("\n}")
        return rest[:end] if end != -1 else rest


    def function_has_inlinehint(ir, name):
        pattern = re.compile(
            r'^define [^\n]*@(?:"' + re.escape(name) + r'"|' + re.escape(name) + r')\([^\n]*\)([^{\n]*)\{',
            re.M,
        )
        match = pattern.search(ir)
        if not match:
            return False
        attrs = match.group(1)
        if re.search(r"\binlinehint\b", attrs):
            return True
        group_ref = re.search(r"#(\d+)", attrs)
        if not group_ref:
            return False
        group = re.search(rf'^attributes #{group_ref.group(1)} = \{{([^\n]*)\}}', ir, re.M)
        return bool(group and re.search(r"\binlinehint\b", group.group(1)))


    def verify_help(agni, work):
        proc = run_cmd([agni, "build", "--help", "--color=never"], work)
        assert proc.returncode == 0, f"build --help failed:\n{proc.stdout}\n{proc.stderr}"
        assert "--lto=off|full" in proc.stdout, f"--lto=off|full missing from build --help:\n{proc.stdout}"


    def verify_release_closure_inline(agni, work):
        src = work / "closure_inline.agni"
        exe = work / f"closure_inline{EXE}"
        cache = work / "cache"
        src.write_text(SOURCE, encoding="utf-8")

        # Sanity check: generic helper exceeds m_RootCalleeMaxBytes (192 bytes).
        helper_start = SOURCE.index("fn for_each_step")
        helper_end = SOURCE.index("\nfn main")
        assert helper_end - helper_start > 250, f"helper too small: {helper_end - helper_start}"

        proc = run_cmd(
            [agni, "build", src, "-o", exe, "--release", "--emit-llvm", "--cache-root", cache, "--format", "json"],
            work,
        )
        assert proc.returncode == 0, f"release build failed:\n{proc.stdout}\n{proc.stderr}"

        run_res = run_cmd([exe], work)
        assert run_res.returncode == 0, f"expected exit 0, got {run_res.returncode}:\n{run_res.stdout}\n{run_res.stderr}"

        slots = [
            path.parent
            for path in cache.rglob("metadata.json")
            if json.loads(path.read_text(encoding="utf-8")).get("output") == str(exe)
        ]
        assert len(slots) == 1, f"expected 1 cache slot for {exe}, found {len(slots)}"
        ir_files = sorted((slots[0] / "ir").glob("*.ll"), key=lambda p: int(p.stem))
        assert ir_files, f"no emitted .ll files under {slots[0] / 'ir'}"

        caller_ll = None
        caller_ir = None
        for path in ir_files:
            text = path.read_text(encoding="utf-8", errors="replace")
            if function_body(text, "agni_fn_main$main") is not None:
                caller_ll = path
                caller_ir = text
                break
        assert caller_ll is not None, f"could not find agni_fn_main$main in {[str(p) for p in ir_files]}"

        # The generic instance must be copied as an internal `.copy` into main's CGU.
        copy_match = re.search(
            r'^define internal [^\n]*@(?:"([^"]*for_each_step[^"]*\.copy)"|([^\s(]*for_each_step[^\s(]*\.copy))\(',
            caller_ir,
            re.M,
        )
        assert copy_match, f"for_each_step .copy missing from caller CGU {caller_ll.name}"
        copy_sym = copy_match.group(1) or copy_match.group(2)
        assert function_has_inlinehint(caller_ir, copy_sym), f"missing inlinehint on {copy_sym}"

        closure_match = re.search(
            r'^define [^\n]*@(?:"([^"]*\$closure[^"]*)"|([^\s(]*\$closure[^\s(]*))\(',
            caller_ir,
            re.M,
        )
        assert closure_match, f"closure definition missing from caller CGU {caller_ll.name}"
        closure_sym = closure_match.group(1) or closure_match.group(2)
        assert function_has_inlinehint(caller_ir, closure_sym), f"missing inlinehint on {closure_sym}"

        clang = find_clang(agni)
        assert clang, "clang required to verify LLVM -O2 inlining"
        opt_ll = work / "caller.o2.ll"
        opt_proc = run_cmd([clang, "-O2", "-S", "-emit-llvm", "-Wno-override-module", caller_ll, "-o", opt_ll], work)
        assert opt_proc.returncode == 0, f"clang -O2 failed:\n{opt_proc.stderr}"
        opt_ir = opt_ll.read_text(encoding="utf-8", errors="replace")

        main_body = function_body(opt_ir, "agni_fn_main$main")
        if main_body is None:
            main_body = function_body(opt_ir, "main")
        assert main_body is not None, "could not find main body in optimized IR"
        assert not re.search(r"\bcall\b[^\n]*for_each_step", main_body), (
            f"uninlined call to for_each_step remained in optimized main:\n{main_body}"
        )
        assert not re.search(r"\bcall\b[^\n]*\$closure", main_body), (
            f"uninlined call to closure remained in optimized main:\n{main_body}"
        )


    def main():
        agni = find_agni(sys.argv[1] if len(sys.argv) > 1 else None)
        if len(sys.argv) > 2:
            work = get_work_dir()
            shutil.rmtree(work, ignore_errors=True)
            work.mkdir(parents=True, exist_ok=True)
            verify_help(agni, work)
            verify_release_closure_inline(agni, work)
        else:
            with tempfile.TemporaryDirectory(prefix="agni-release-closure-inline-") as tmp:
                work = Path(tmp)
                verify_help(agni, work)
                verify_release_closure_inline(agni, work)
        print("OK")

    class _WrappedScriptTests(unittest.TestCase):
        def test_release_closure_inline(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['release_closure_inline', str(get_compiler()), str(get_work_dir() / 'release_closure_inline')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("ReleaseClosureInlineTests", _WrappedScriptTests)]


def _section_w2b_l4_lowering_fixes() -> list[tuple[str, type[unittest.TestCase]]]:
    import subprocess

    EXE_EXT = ".exe" if os.name == "nt" else ""

    class W2BL4LoweringFixTests(unittest.TestCase):
        def setUp(self) -> None:
            self._tmp = tempfile.TemporaryDirectory(prefix="w2b_l4-")
            self.addCleanup(self._tmp.cleanup)
            self.root = Path(self._tmp.name).resolve()
            self.std_cache = self.root / "std-cache"
            self.std_cache.mkdir()
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.std_cache),
                AGNI_INTERNAL_SINK_CHECK="",
            )

        def _build_and_run(
            self,
            name: str,
            source: str,
            *,
            opt_level: int = 2,
            expected_exit: int = 0,
            extra_args: list[str] | None = None,
        ) -> subprocess.CompletedProcess[str]:
            src = self.root / f"{name}.agni"
            exe = self.root / f"{name}_O{opt_level}{EXE_EXT}"
            cache = self.root / f"cache_{name}_O{opt_level}"
            src.write_text(source, encoding="utf-8")
            cmd = [
                str(get_compiler()),
                "build",
                str(src),
                "-o",
                str(exe),
                "--cache-root",
                str(cache),
                "--no-daemon",
                "--debug=none",
                f"--opt-level={opt_level}",
            ]
            if extra_args:
                cmd.extend(extra_args)
            res = subprocess.run(cmd, cwd=self.root, env=self.env, capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, f"{name} O{opt_level} build failed:\n{res.stdout}\n{res.stderr}")
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, f"{name} O{opt_level} run failed:\n{run.stdout}\n{run.stderr}")
            return run

        def test_cr286_loop_proof_traverses_update_base(self) -> None:
            src_grow = """module main;

struct S {
    a: i32;
    b: i32;
}

fn grow_bound(bound: &mut usize, base: S): S {
    *bound = 8;
    return base;
}

fn run_loop(data: Slice<i32>, init_bound: usize): i32 {
    var n: usize = init_bound;
    var acc: i32 = 0;
    let base = S { a: 1, b: 2 };
    for (var i: usize = 0; i < n; i += 1) {
        acc += data[i];
        let u = S { a: 9, ..grow_bound(&mut n, base) };
        acc += u.a + u.b;
    }
    return acc;
}

fn main(): i32 {
    let data: i32[4] = [10, 20, 30, 40];
    return run_loop(data[..], 2);
}
"""
            for opt in (0, 2):
                src = self.root / f"cr286_grow.agni"
                exe = self.root / f"cr286_grow_O{opt}{EXE_EXT}"
                cache = self.root / f"cache_cr286_grow_O{opt}"
                src.write_text(src_grow, encoding="utf-8")
                res = subprocess.run(
                    [
                        str(get_compiler()),
                        "build",
                        str(src),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(cache),
                        "--no-daemon",
                        "--debug=none",
                        f"--opt-level={opt}",
                    ],
                    cwd=self.root,
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, f"cr286_grow O{opt} build failed:\n{res.stdout}\n{res.stderr}")
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertNotEqual(run.returncode, 0, f"cr286_grow O{opt} expected P0006 panic:\n{run.stdout}\n{run.stderr}")
                self.assertIn("P0006", run.stderr + run.stdout, f"cr286_grow O{opt} missing P0006:\n{run.stdout}\n{run.stderr}")

            src_shrink = """module main;

struct S {
    a: i32;
    b: i32;
}

fn mutate_bound(bound: &mut usize, base: S): S {
    if (*bound > 1) {
        *bound = 1;
    }
    return base;
}

fn run_loop(data: Slice<i32>, init_bound: usize): i32 {
    var n: usize = init_bound;
    var acc: i32 = 0;
    let base = S { a: 1, b: 2 };
    for (var i: usize = 0; i < n; i += 1) {
        acc += data[i];
        let u = S { a: 9, ..mutate_bound(&mut n, base) };
        acc += u.a + u.b;
    }
    return acc;
}

fn main(): i32 {
    let data: i32[4] = [10, 20, 30, 40];
    let got = run_loop(data[..], 4);
    if (got != 21) {
        return 1;
    }
    return 0;
}
"""
            self._build_and_run("cr286_shrink", src_shrink, opt_level=0)
            self._build_and_run("cr286_shrink", src_shrink, opt_level=2)

        def test_cr288_constant_array_of_nonzero_simd_literals(self) -> None:
            src = """module main;

fn main(): i32 {
    let zeros: Simd<i32, 4>[2] = [[0, 0, 0, 0], [0, 0, 0, 0]];
    let nonzeros: Simd<i32, 4>[2] = [[1, 2, 3, 4], [5, 6, 7, 8]];
    let mixed: Simd<i32, 4>[2] = [[0, 0, 0, 0], [9, 10, 11, 12]];
    let sum = zeros[0].reduce_add() + nonzeros[0].reduce_add() + nonzeros[1].reduce_add() + mixed[1].reduce_add();
    if (sum != 78) {
        return 1;
    }
    return 0;
}
"""
            self._build_and_run("cr288", src, opt_level=0)
            self._build_and_run("cr288", src, opt_level=2)

        def test_cr289_try_assignment_keeps_old_value_for_defer(self) -> None:
            src = """module main;

struct Big {
    a: i64;
    b: i64;
    c: i64;
    d: i64;
    e: i64;
}

fn maybe(fail: bool, v: i64): i64 fails i32 {
    if (fail) {
        return err(1);
    }
    return ok(v);
}

fn run_case(fail: bool, out: &mut i64): i64 fails i32 {
    var target = Big { a: 10, b: 20, c: 30, d: 40, e: 50 };
    defer {
        *out = target.a + target.b + target.c + target.d + target.e;
    }
    target = Big { a: 100, b: 200, c: 300, d: 400, e: try maybe(fail, 500) };
    return ok(target.e);
}

fn main(): i32 {
    var obs_fail: i64 = 0;
    match run_case(true, &mut obs_fail) {
        ok(_) => { return 1; },
        err(_) => {},
    }
    if (obs_fail != 150) {
        return 2;
    }
    var obs_ok: i64 = 0;
    match run_case(false, &mut obs_ok) {
        ok(v) => { if (v != 500) { return 3; } },
        err(_) => { return 4; },
    }
    if (obs_ok != 1500) {
        return 5;
    }
    return 0;
}
"""
            self._build_and_run("cr289", src, opt_level=0)
            self._build_and_run("cr289", src, opt_level=2)

        def test_cr290_owned_interface_with_parents_drops_once(self) -> None:
            src = """module main;

interface Base {
    fn base(): i32;
}

interface Child: Base {
    fn child(): i32;
}

interface Left: Base {}
interface Right: Base {}
interface Diamond: Left, Right {
    fn diam(): i32;
}

interface Solo {
    fn solo(): i32;
}

struct Obj: Child, Diamond, Solo {
    v: i32;
    drops: u64*;
}

fn Obj.base(): i32 => self.v;
fn Obj.child(): i32 => self.v + 1;
fn Obj.diam(): i32 => self.v + 2;
fn Obj.solo(): i32 => self.v + 3;

drop fn Obj(self: &mut Obj) {
    unsafe {
        *self.drops += 1;
    }
}

fn main(): i32 {
    var drops: u64 = 0;
    unsafe {
        {
            let c: own Child = new Obj { v: 10, drops: &raw mut drops } as own Child;
            if (c.base() != 10 || c.child() != 11) { return 1; }
        }
        if (drops != 1) { return 2; }
        {
            let d: own Diamond = new Obj { v: 20, drops: &raw mut drops } as own Diamond;
            if (d.base() != 20 || d.diam() != 22) { return 3; }
        }
        if (drops != 2) { return 4; }
        {
            let s: own Solo = new Obj { v: 30, drops: &raw mut drops } as own Solo;
            if (s.solo() != 33) { return 5; }
        }
        if (drops != 3) { return 6; }
    }
    return 0;
}
"""
            self._build_and_run("cr290", src, opt_level=0)
            self._build_and_run("cr290", src, opt_level=2)

        def test_cr295_and_cr296_defer_owned_enum_match_and_if_let(self) -> None:
            src = """module main;

struct Tracked {
    id: u64;
    drops: u64*;
}

drop fn Tracked(self: &mut Tracked) {
    unsafe {
        *self.drops += 1;
    }
}

enum Msg {
    one { t: Tracked },
    none,
}

fn make_msg(flag: bool, drops: u64*): Msg {
    if (flag) {
        return Msg::one { t: Tracked { id: 7, drops: drops } };
    }
    return Msg::none;
}

fn make_opt(flag: bool, drops: u64*): Tracked? {
    if (flag) {
        return Tracked { id: 9, drops: drops };
    }
    return null;
}

fn run_case(early: bool, drops: u64*, seen: &mut u64): i32 {
    defer {
        match make_msg(true, drops) {
            Msg::one { t } => { *seen += t.id; },
            Msg::none => {},
        }
        if let v = make_opt(true, drops) {
            *seen += v.id;
        }
    }
    if (early) {
        return 1;
    }
    var holder: Tracked = Tracked { id: 100, drops: drops };
    *seen += holder.id;
    return 2;
}

fn main(): i32 {
    var drops: u64 = 0;
    var seen: u64 = 0;
    unsafe {
        if (run_case(true, &raw mut drops, &mut seen) != 1) { return 1; }
        if (drops != 2 || seen != 16) { return 2; }
        if (run_case(false, &raw mut drops, &mut seen) != 2) { return 3; }
        if (drops != 5 || seen != 132) { return 4; }
    }
    return 0;
}
"""
            self._build_and_run("cr295_296", src, opt_level=0)
            self._build_and_run("cr295_296", src, opt_level=2)

        def test_cr297_if_let_stmt_null_provenance_pointer(self) -> None:
            src = """module main;

import std::memory::core as memory;

fn count_addr(calls: &mut i32, addr: usize): usize {
    *calls += 1;
    return addr;
}

fn main(): i32 {
    var calls: i32 = 0;
    var taken: i32 = 0;
    unsafe {
        let p0: i32*? = memory::without_provenance<i32>(count_addr(&mut calls, 0));
        if let p = p0 {
            discard p;
            taken = 1;
        } else {
            taken = 2;
        }
    }
    if (calls != 1 || taken != 2) { return 1; }

    calls = 0;
    taken = 0;
    unsafe {
        let p1: i32*? = memory::with_exposed_provenance<i32>(count_addr(&mut calls, 0));
        if let p = p1 {
            discard p;
            taken = 1;
        } else {
            taken = 2;
        }
    }
    if (calls != 1 || taken != 2) { return 2; }

    calls = 0;
    taken = 0;
    unsafe {
        let p2: i32*? = memory::without_provenance<i32>(count_addr(&mut calls, 16));
        if let p = p2 {
            discard p;
            taken = 1;
        } else {
            taken = 2;
        }
    }
    if (calls != 1 || taken != 1) { return 3; }

    calls = 0;
    taken = 0;
    unsafe {
        let p3: i32*? = memory::with_exposed_provenance<i32>(count_addr(&mut calls, 16));
        if let p = p3 {
            discard p;
            taken = 1;
        } else {
            taken = 2;
        }
    }
    if (calls != 1 || taken != 1) { return 4; }

    calls = 0;
    var e_zero: i32 = 0;
    unsafe {
        let p4: i32*? = memory::without_provenance<i32>(count_addr(&mut calls, 0));
        e_zero = if let p = p4 { 1 } else { 2 };
    }
    if (calls != 1 || e_zero != 2) { return 5; }

    calls = 0;
    var e_nonzero: i32 = 0;
    unsafe {
        let p5: i32*? = memory::with_exposed_provenance<i32>(count_addr(&mut calls, 16));
        e_nonzero = if let p = p5 { 1 } else { 2 };
    }
    if (calls != 1 || e_nonzero != 1) { return 6; }

    return 0;
}
"""
            self._build_and_run("cr297", src, opt_level=0)
            self._build_and_run("cr297", src, opt_level=2)

        def test_cr298_nested_enum_match_drop_flags(self) -> None:
            src = """module main;

struct Tracked {
    id: u64;
    drops: u64*;
}

drop fn Tracked(self: &mut Tracked) {
    unsafe {
        *self.drops += 1;
    }
}

struct Wrap {
    keep: Tracked;
    extra: Tracked;
}

enum Outer {
    pair { w: Wrap },
    empty,
}

fn main(): i32 {
    var outer_drops: u64 = 0;
    var inner_drops: u64 = 0;
    unsafe {
        let a = Outer::pair {
            w: Wrap {
                keep: Tracked { id: 1, drops: &raw mut outer_drops },
                extra: Tracked { id: 2, drops: &raw mut outer_drops },
            },
        };
        let b = Outer::pair {
            w: Wrap {
                keep: Tracked { id: 3, drops: &raw mut inner_drops },
                extra: Tracked { id: 4, drops: &raw mut inner_drops },
            },
        };
        match move a {
            Outer::pair { w: Wrap { keep: k1, .. } } => {
                match move b {
                    Outer::pair { w: Wrap { keep: k2, .. } } => {
                        if (k1.id + k2.id != 4) { return 1; }
                    },
                    Outer::empty => { return 2; },
                }
            },
            Outer::empty => { return 3; },
        }
    }
    if (outer_drops != 2 || inner_drops != 2) {
        return 4;
    }
    return 0;
}
"""
            self._build_and_run("cr298", src, opt_level=0)
            self._build_and_run("cr298", src, opt_level=2)

        def test_u011_panic_gate_generic_async_frame_lifetime(self) -> None:
            src = """module main;

import std::task as task;

async fn wrap_value<T: Owned>(v: T): T {
    return v;
}

export C fn safe_add(a: c_int, b: c_int): c_int {
    return a +% b;
}

fn main(): i32 {
    let x = task::block_on(wrap_value<i32>(42));
    if (x != 42) {
        return 1;
    }
    unsafe {
        if (safe_add(10, 32) != 42) {
            return 2;
        }
    }
    return 0;
}
"""
            self._build_and_run(
                "u011",
                src,
                opt_level=0,
                extra_args=["--deny-panic-from=safe_add"],
            )
            self._build_and_run(
                "u011",
                src,
                opt_level=2,
                extra_args=["--deny-panic-from=safe_add"],
            )

    return [("W2BL4LoweringFixTests", W2BL4LoweringFixTests)]


def _section_w3a_l3_publication_safety() -> list[tuple[str, type[unittest.TestCase]]]:
    """Wave 3A Lane 3 publication safety regression tests (CR-051, CR-065,
    CR-068, CR-069, CR-070, CR-104, CR-105, CR-106, CR-107, CR-109, CR-119).
    """

    import concurrent.futures
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import unittest

    EXE_EXT = ".exe" if os.name == "nt" else ""
    LIB_EXT = ".lib" if os.name == "nt" else ".a"

    class W3AL3PublicationSafetyTests(unittest.TestCase):
        def setUp(self) -> None:
            self.agni = get_compiler()
            self.case_dir = get_work_dir() / "w3a_l3" / self._testMethodName
            if self.case_dir.exists():
                shutil.rmtree(self.case_dir)
            self.case_dir.mkdir(parents=True)
            self.std_cache = self.case_dir / "std-cache"
            self.std_cache.mkdir()

        def _env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
            env = os.environ.copy()
            env.pop("AGNI_INTERNAL_TIMINGS_DETAIL", None)
            env.pop("AGNI_NO_INCREMENTAL", None)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = str(self.std_cache)
            if extra:
                env.update(extra)
            return env

        def _run(
            self,
            args: list[str],
            *,
            cwd: Path | None = None,
            extra_env: dict[str, str] | None = None,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(self.agni), *args],
                cwd=str(cwd or self.case_dir),
                env=self._env(extra_env),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=180,
                check=False,
            )

        def test_cr051_timings_detail_overlap_refused_before_writing_either(self) -> None:
            src_dir = self.case_dir / "ws"
            src_dir.mkdir()
            timings_path = src_dir / "report.json"
            # Embed `<timings>.detail.json` so detail publication would clobber
            # a protected build input on every platform (no symlink privileges needed).
            detail_as_input = src_dir / "report.json.detail.json"
            original_payload = "protected-input-bytes"
            detail_as_input.write_text(original_payload, encoding="utf-8")
            main_src = src_dir / "main.agni"
            main_src.write_text(
                "module main;\n"
                'fn main(): i32 { discard @build::embed_text("report.json.detail.json"); return 0; }\n',
                encoding="utf-8",
            )
            cache = self.case_dir / "cache"
            out_exe = self.case_dir / f"app{EXE_EXT}"

            # Slow path (build).
            res = self._run(
                [
                    "build",
                    str(main_src),
                    "-o",
                    str(out_exe),
                    "--cache-root",
                    str(cache),
                    "--timings",
                    str(timings_path),
                    "--no-daemon",
                ],
                cwd=src_dir,
                extra_env={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"},
            )
            self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("E0005", res.stdout + res.stderr)
            self.assertFalse(timings_path.exists(), "timings report must not be written when detail path overlaps input")
            self.assertEqual(detail_as_input.read_text(encoding="utf-8"), original_payload)

            # Warm check cache, then verify check-cache hit also refuses before writing either report.
            warm = self._run(
                ["check", str(main_src), "--cache-root", str(cache), "--no-daemon"],
                cwd=src_dir,
            )
            self.assertEqual(warm.returncode, 0, warm.stdout + warm.stderr)
            hit_refused = self._run(
                [
                    "check",
                    str(main_src),
                    "--cache-root",
                    str(cache),
                    "--timings",
                    str(timings_path),
                    "--no-daemon",
                ],
                cwd=src_dir,
                extra_env={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"},
            )
            self.assertNotEqual(hit_refused.returncode, 0, hit_refused.stdout + hit_refused.stderr)
            self.assertIn("E0005", hit_refused.stdout + hit_refused.stderr)
            self.assertFalse(timings_path.exists(), "check cache hit must not write timings when detail overlaps input")
            self.assertEqual(detail_as_input.read_text(encoding="utf-8"), original_payload)

        def test_cr065_concurrent_json_project_builds_unique_timings_cleanup(self) -> None:
            proj = self.case_dir / "proj"
            new_res = self._run(["new", str(proj)])
            self.assertEqual(new_res.returncode, 0, new_res.stdout + new_res.stderr)
            manifest = proj / "agni.toml"
            cache = proj / ".agni" / "compiler"

            def _build_once(idx: int) -> subprocess.CompletedProcess[str]:
                return self._run(
                    [
                        "build",
                        "--manifest-path",
                        str(manifest),
                        "--offline",
                        "--format",
                        "json",
                    ],
                    cwd=proj,
                    extra_env={"AGNI_INTERNAL_TIMINGS_DETAIL": "1"},
                )

            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                results = list(pool.map(_build_once, (0, 1)))
            for res in results:
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            leftovers = list(cache.glob(".timings-phase-*"))
            self.assertEqual(leftovers, [], f"unexpected leaked timings scratch files: {leftovers}")

        def test_cr068_cr070_copy_to_preflight_without_integration_and_exclusive_staging(self) -> None:
            proj = self.case_dir / "copy-proj"
            new_res = self._run(["new", str(proj)])
            self.assertEqual(new_res.returncode, 0, new_res.stdout + new_res.stderr)
            manifest = proj / "agni.toml"
            base = manifest.read_text(encoding="utf-8")

            # CR-068: copy_to pointing to an existing regular file must fail preflight
            # even for an ordinary project without an integration.
            blocking_file = proj / "not-a-dir"
            blocking_file.write_text("file", encoding="utf-8")
            manifest.write_text(
                base + '\n[build]\ncopy_to = "not-a-dir"\n',
                encoding="utf-8",
            )
            bad = self._run(["build", "--manifest-path", str(manifest), "--offline"], cwd=proj)
            self.assertNotEqual(bad.returncode, 0, bad.stdout + bad.stderr)
            self.assertIn("PKG0002", bad.stdout + bad.stderr)

            # CR-070: pre-existing `.agni-copy.tmp` file in copy_to must never be
            # overwritten or deleted by publication.
            dist = proj / "dist"
            dist.mkdir()
            exe_name = f"copy-proj{EXE_EXT}"
            sentinel = dist / f".{exe_name}.agni-copy.tmp"
            sentinel.write_text("keep-me", encoding="utf-8")
            manifest.write_text(
                base + '\n[build]\ncopy_to = "dist"\n',
                encoding="utf-8",
            )
            good = self._run(["build", "--manifest-path", str(manifest), "--offline"], cwd=proj)
            self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
            self.assertTrue((dist / exe_name).is_file())
            self.assertEqual(sentinel.read_text(encoding="utf-8"), "keep-me")

        def test_cr069_publish_failure_preserves_prior_artifact_set(self) -> None:
            lib_proj = self.case_dir / "lib-copy-proj"
            new_res = self._run(["new", str(lib_proj), "--lib"])
            self.assertEqual(new_res.returncode, 0, new_res.stdout + new_res.stderr)
            manifest = lib_proj / "agni.toml"
            base = manifest.read_text(encoding="utf-8")
            dist = lib_proj / "lib-dist"
            dist.mkdir()
            manifest.write_text(
                base
                + '\n[lib]\nkind = "static"\nname = "demo"\nheader = "include/demo.h"\n'
                + '\n[build]\ncopy_to = "lib-dist"\n',
                encoding="utf-8",
            )
            lib_src = lib_proj / "src" / "lib.agni"
            lib_src.write_text(
                "module demo;\nexport C fn add_one(x: c_int): c_int { return x +% 1; }\n",
                encoding="utf-8",
            )
            lib_name = f"{'' if os.name == 'nt' else 'lib'}demo{LIB_EXT}"
            dist_lib = dist / lib_name
            dist_hdr = dist / "demo.h"

            v1 = self._run(["build", "--manifest-path", str(manifest), "--offline"], cwd=lib_proj)
            self.assertEqual(v1.returncode, 0, v1.stdout + v1.stderr)
            self.assertTrue(dist_lib.is_file(), list(dist.iterdir()))
            self.assertTrue(dist_hdr.is_file(), list(dist.iterdir()))
            v1_lib_bytes = dist_lib.read_bytes()
            v1_hdr_text = dist_hdr.read_text(encoding="utf-8")
            self.assertIn("add_one", v1_hdr_text)

            # Force sidecar/header publication failure during v2 build by occupying
            # `dist/demo.h` with a directory, then verify the prior v1 library is
            # preserved intact (no mixed generation) and no staging temps leak.
            dist_hdr.unlink()
            dist_hdr.mkdir()
            lib_src.write_text(
                "module demo;\nexport C fn add_two(x: c_int): c_int { return x +% 2; }\n",
                encoding="utf-8",
            )
            v2_fail = self._run(["build", "--manifest-path", str(manifest), "--offline"], cwd=lib_proj)
            self.assertNotEqual(v2_fail.returncode, 0, v2_fail.stdout + v2_fail.stderr)
            self.assertIn("PKG0002", v2_fail.stdout + v2_fail.stderr)
            self.assertEqual(dist_lib.read_bytes(), v1_lib_bytes, "prior library must remain intact on failed publish")
            self.assertTrue(dist_hdr.is_dir())
            leaked_temps = [p for p in dist.iterdir() if ".agni-copy-" in p.name or ".agni-backup-" in p.name]
            self.assertEqual(leaked_temps, [], f"leaked staging/backup files: {leaked_temps}")

            # Removing the blocking directory allows v2 to publish cleanly as a complete set.
            dist_hdr.rmdir()
            v2_ok = self._run(["build", "--manifest-path", str(manifest), "--offline"], cwd=lib_proj)
            self.assertEqual(v2_ok.returncode, 0, v2_ok.stdout + v2_ok.stderr)
            self.assertTrue(dist_hdr.is_file())
            self.assertIn("add_two", dist_hdr.read_text(encoding="utf-8"))
            leaked_temps = [p for p in dist.iterdir() if ".agni-copy-" in p.name or ".agni-backup-" in p.name]
            self.assertEqual(leaked_temps, [], f"leaked staging/backup files after recovery: {leaked_temps}")

        def test_cr104_emit_artifacts_preflight_complete_set(self) -> None:
            ws = self.case_dir / "emit-ws"
            ws.mkdir()
            helper = ws / "helper.agni"
            helper.write_text(
                "module helper;\npub fn bump(x: i32): i32 { return x +% 1; }\n",
                encoding="utf-8",
            )
            main_src = ws / "main.agni"
            main_src.write_text(
                "module main;\nimport helper;\nfn main(): i32 { return helper::bump(0) -% 1; }\n",
                encoding="utf-8",
            )
            emit_dir = self.case_dir / "emit-out"
            emit_dir.mkdir()
            # Late conflicting output: `<stem>.s` is a directory while `mir` precedes `asm`.
            conflict_s = emit_dir / "app.s"
            conflict_s.mkdir()
            out_exe = self.case_dir / f"app{EXE_EXT}"
            res = self._run(
                [
                    "build",
                    str(main_src),
                    "-o",
                    str(out_exe),
                    "--cache-root",
                    str(self.case_dir / "cache"),
                    "--emit=mir,asm",
                    f"--emit-dir={emit_dir}",
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertFalse((emit_dir / "app.mir").exists(), "earlier emit artifact must not be written on conflict")
            self.assertTrue(conflict_s.is_dir())

        def test_cr105_cr106_cr107_library_header_validation_and_noop(self) -> None:
            ws = self.case_dir / "lib-ws"
            ws.mkdir()
            src = ws / "demo.agni"
            src_text = (
                "module demo;\n"
                "export C fn add_one(x: c_int): c_int { return x +% 1; }\n"
            )
            src.write_text(src_text, encoding="utf-8")
            out_lib = self.case_dir / f"libdemo{LIB_EXT}"
            cache = self.case_dir / "lib-cache"

            # CR-105: header aliasing the library output via normalized path.
            alias_dir = self.case_dir / "sub"
            alias_dir.mkdir()
            aliased_header = alias_dir / ".." / out_lib.name
            res_alias = self._run(
                [
                    "build",
                    str(src),
                    "--lib",
                    "static",
                    "-o",
                    str(out_lib),
                    "--emit-header",
                    str(aliased_header),
                    "--cache-root",
                    str(cache),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertNotEqual(res_alias.returncode, 0, res_alias.stdout + res_alias.stderr)
            self.assertIn("E0005", res_alias.stdout + res_alias.stderr)
            self.assertFalse(out_lib.exists(), "library must not be produced when header aliases output")

            # CR-106: header overlapping an input source must be refused without modifying input.
            res_input = self._run(
                [
                    "build",
                    str(src),
                    "--lib",
                    "static",
                    "-o",
                    str(out_lib),
                    "--emit-header",
                    str(src),
                    "--cache-root",
                    str(cache),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertNotEqual(res_input.returncode, 0, res_input.stdout + res_input.stderr)
            self.assertIn("E0005", res_input.stdout + res_input.stderr)
            self.assertEqual(src.read_text(encoding="utf-8"), src_text)

            # Distinct header control + CR-107 same-length edit detection.
            hdr = self.case_dir / "demo.h"
            build1 = self._run(
                [
                    "build",
                    str(src),
                    "--lib",
                    "static",
                    "-o",
                    str(out_lib),
                    "--emit-header",
                    str(hdr),
                    "--cache-root",
                    str(cache),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertEqual(build1.returncode, 0, build1.stdout + build1.stderr)
            expected_hdr = hdr.read_text(encoding="utf-8")
            self.assertIn("add_one", expected_hdr)
            st_clean = hdr.stat()

            # Rebuild unchanged: header must remain untouched.
            build2 = self._run(
                [
                    "build",
                    str(src),
                    "--lib",
                    "static",
                    "-o",
                    str(out_lib),
                    "--emit-header",
                    str(hdr),
                    "--cache-root",
                    str(cache),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertEqual(build2.returncode, 0, build2.stdout + build2.stderr)
            self.assertEqual(hdr.read_text(encoding="utf-8"), expected_hdr)
            self.assertEqual(hdr.stat().st_mtime_ns, st_clean.st_mtime_ns)

            # Edit header WITHOUT changing length AND preserve mtime.
            corrupted = expected_hdr.replace("add_one", "bad_one", 1)
            self.assertEqual(len(corrupted), len(expected_hdr))
            hdr.write_text(corrupted, encoding="utf-8")
            os.utime(hdr, ns=(st_clean.st_atime_ns, st_clean.st_mtime_ns))

            build3 = self._run(
                [
                    "build",
                    str(src),
                    "--lib",
                    "static",
                    "-o",
                    str(out_lib),
                    "--emit-header",
                    str(hdr),
                    "--cache-root",
                    str(cache),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertEqual(build3.returncode, 0, build3.stdout + build3.stderr)
            self.assertEqual(hdr.read_text(encoding="utf-8"), expected_hdr)

        def test_cr109_concurrent_cold_runtime_staging(self) -> None:
            ws = self.case_dir / "rt-ws"
            ws.mkdir()
            src = ws / "main.agni"
            src.write_text("module main;\nfn main(): i32 { return 7; }\n", encoding="utf-8")
            shared_cache = self.case_dir / "rt-cache"
            rt_dir = shared_cache / "embedded-runtime"
            rt_dir.mkdir(parents=True)
            sentinel = rt_dir / ".rt-sentinel.tmp-0-1"
            sentinel.write_text("do-not-touch", encoding="utf-8")

            def _build_exe(idx: int) -> Path:
                out_exe = self.case_dir / f"rt_{idx}{EXE_EXT}"
                res = self._run(
                    [
                        "build",
                        str(src),
                        "-o",
                        str(out_exe),
                        "--cache-root",
                        str(shared_cache),
                        "--no-daemon",
                    ],
                    cwd=ws,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                return out_exe

            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                exes = list(pool.map(_build_exe, (0, 1)))
            for exe in exes:
                run_res = subprocess.run([str(exe)], capture_output=True, timeout=30, check=False)
                self.assertEqual(run_res.returncode, 7)
            self.assertEqual(sentinel.read_text(encoding="utf-8"), "do-not-touch")

        def test_cr119_emit_obj_retires_stale_cgu_objects_after_success(self) -> None:
            ws = self.case_dir / "obj-ws"
            ws.mkdir()
            src = ws / "main.agni"
            src.write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
            obj_dir = self.case_dir / "objs"
            obj_dir.mkdir()
            stale_files = [obj_dir / f"cgu-{i}.o" for i in range(2, 6)]
            for sf in stale_files:
                sf.write_bytes(b"stale-obj")
            unrelated = [
                obj_dir / "keep.o",
                obj_dir / "cgu-02.o",
                obj_dir / "notes.txt",
            ]
            for uf in unrelated:
                uf.write_bytes(b"preserve")

            # Failing rebuild must retain the entire prior generation.
            bad_src = ws / "bad.agni"
            bad_src.write_text("module main;\nfn main(: i32 { return 0; }\n", encoding="utf-8")
            fail = self._run(
                [
                    "build",
                    str(bad_src),
                    "--emit-obj",
                    "-o",
                    str(obj_dir),
                    "--cache-root",
                    str(self.case_dir / "obj-cache"),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertNotEqual(fail.returncode, 0)
            for sf in stale_files:
                self.assertTrue(sf.is_file(), f"failed rebuild must retain {sf}")

            # Successful rebuild retires only canonical superseded `cgu-<n>.o`.
            ok = self._run(
                [
                    "build",
                    str(src),
                    "--emit-obj",
                    "-o",
                    str(obj_dir),
                    "--cache-root",
                    str(self.case_dir / "obj-cache"),
                    "--no-daemon",
                ],
                cwd=ws,
            )
            self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
            self.assertTrue((obj_dir / "cgu-0.o").is_file())
            for sf in stale_files:
                self.assertFalse(sf.exists(), f"stale object {sf} should have been retired after success")
            for uf in unrelated:
                self.assertTrue(uf.is_file(), f"unrelated file {uf} must be preserved")
                self.assertEqual(uf.read_bytes(), b"preserve")

    return [("W3AL3PublicationSafetyTests", W3AL3PublicationSafetyTests)]


def _section_w3b_l6_daemon_hardening() -> list[tuple[str, type[unittest.TestCase]]]:
    """Wave 3B Lane 6 regression tests (CR-225 / CR-237 live CLI RPC response deadlines)."""

    class W3BL6DaemonHardeningTests(unittest.TestCase):
        def test_cr225_cr237_status_and_stop_bound_stalled_peer(self) -> None:
            import socket as _socket
            import subprocess as _subprocess
            import threading as _threading
            import time as _time

            agni = AGNI_EXE
            self.assertTrue(agni.is_file(), f"missing agni executable: {agni}")

            for idx, flag in enumerate(("--daemon-status", "--daemon-stop")):
                stop_evt = _threading.Event()
                accepted_evt = _threading.Event()
                ready_evt = _threading.Event()

                if os.name == "nt":
                    import ctypes
                    from ctypes import wintypes

                    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
                    PIPE_ACCESS_DUPLEX = 0x00000003
                    PIPE_TYPE_BYTE = 0x00000000
                    PIPE_READMODE_BYTE = 0x00000000
                    PIPE_WAIT = 0x00000000
                    PIPE_REJECT_REMOTE_CLIENTS = 0x00000008
                    INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
                    ERROR_PIPE_CONNECTED = 535

                    kernel32.CreateNamedPipeW.argtypes = [
                        wintypes.LPCWSTR,
                        wintypes.DWORD,
                        wintypes.DWORD,
                        wintypes.DWORD,
                        wintypes.DWORD,
                        wintypes.DWORD,
                        wintypes.DWORD,
                        ctypes.c_void_p,
                    ]
                    kernel32.CreateNamedPipeW.restype = wintypes.HANDLE
                    kernel32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
                    kernel32.ConnectNamedPipe.restype = wintypes.BOOL
                    kernel32.DisconnectNamedPipe.argtypes = [wintypes.HANDLE]
                    kernel32.DisconnectNamedPipe.restype = wintypes.BOOL
                    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
                    kernel32.CloseHandle.restype = wintypes.BOOL

                    endpoint = f"\\\\.\\pipe\\agni-cr237-live-{os.getpid()}-{idx}-{_time.monotonic_ns()}"

                    def _serve_stalled_pipe() -> None:
                        h = kernel32.CreateNamedPipeW(
                            endpoint,
                            PIPE_ACCESS_DUPLEX,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            1,
                            4096,
                            4096,
                            0,
                            None,
                        )
                        if h == INVALID_HANDLE_VALUE:
                            ready_evt.set()
                            return
                        ready_evt.set()
                        ok = bool(kernel32.ConnectNamedPipe(h, None)) or ctypes.get_last_error() == ERROR_PIPE_CONNECTED
                        if ok:
                            accepted_evt.set()
                            stop_evt.wait(timeout=6.0)
                        kernel32.DisconnectNamedPipe(h)
                        kernel32.CloseHandle(h)

                    server = _threading.Thread(target=_serve_stalled_pipe, daemon=True)
                    server.start()
                    ready_evt.wait(timeout=2.0)
                    _time.sleep(0.05)
                    try:
                        env = os.environ.copy()
                        env["AGNI_DAEMON_SOCKET"] = endpoint
                        t0 = _time.monotonic()
                        res = _subprocess.run(
                            [str(agni), flag],
                            env=env,
                            capture_output=True,
                            text=True,
                            timeout=6.0,
                            check=False,
                        )
                        elapsed = _time.monotonic() - t0
                        self.assertLess(elapsed, 5.0, f"{flag} blocked {elapsed:.2f}s against stalled peer")
                        self.assertIsNotNone(res.returncode)
                    finally:
                        stop_evt.set()
                        if not accepted_evt.is_set():
                            try:
                                with open(endpoint, "r+b", buffering=0):
                                    pass
                            except OSError:
                                pass
                        server.join(timeout=2.0)
                        self.assertTrue(accepted_evt.is_set(), f"{flag}: mock stalled pipe never accepted connection")
                else:
                    with tempfile.TemporaryDirectory(prefix="cr237_sock_") as tmp:
                        os.chmod(tmp, 0o700)
                        sock_path = os.path.join(tmp, f"stalled-{idx}.sock")
                        srv = _socket.socket(_socket.AF_UNIX, _socket.SOCK_STREAM)
                        srv.bind(sock_path)
                        os.chmod(sock_path, 0o600)
                        srv.listen(4)
                        srv.settimeout(0.2)

                        def _serve_stalled_sock() -> None:
                            clients: list[_socket.socket] = []
                            ready_evt.set()
                            try:
                                while not stop_evt.is_set():
                                    try:
                                        conn, _ = srv.accept()
                                    except _socket.timeout:
                                        continue
                                    except OSError:
                                        break
                                    accepted_evt.set()
                                    clients.append(conn)
                            finally:
                                for conn in clients:
                                    conn.close()
                                srv.close()

                        server = _threading.Thread(target=_serve_stalled_sock, daemon=True)
                        server.start()
                        ready_evt.wait(timeout=2.0)
                        try:
                            env = os.environ.copy()
                            env["AGNI_DAEMON_SOCKET"] = sock_path
                            t0 = _time.monotonic()
                            res = _subprocess.run(
                                [str(agni), flag],
                                env=env,
                                capture_output=True,
                                text=True,
                                timeout=6.0,
                                check=False,
                            )
                            elapsed = _time.monotonic() - t0
                            self.assertLess(elapsed, 5.0, f"{flag} blocked {elapsed:.2f}s against stalled peer")
                            self.assertIsNotNone(res.returncode)
                        finally:
                            stop_evt.set()
                            server.join(timeout=2.0)
                            self.assertTrue(
                                accepted_evt.is_set(), f"{flag}: mock stalled socket never accepted connection"
                            )

    return [("W3BL6DaemonHardeningTests", W3BL6DaemonHardeningTests)]


for _factory in (
    _section_daemon_budgets,
    _section_generics_partition,
    _section_lowering_ir_quality,
    _section_safe_codegen_opt,
    _section_pgo_and_lto,
    _section_parallel_scalability,
    _section_rollout_qualification,
    _section_daemon_warm,
    _section_fast_x64,
    _section_single_binary_test,
    _section_daemon_ast,
    _section_comdat,
    _section_link_demand,
    _section_backend_matrix,
    _section_specialization_plan,
    _section_release_closure_inline,
    _section_w2b_l4_lowering_fixes,
    _section_w3a_l3_publication_safety,
    _section_w3b_l6_daemon_hardening,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
