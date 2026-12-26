"""P04 live daemon budget, isolation, cancellation, and mini-soak tests.

Usage:
    python -I tests/test_p04_daemon_budgets.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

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

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None and WORK_ROOT is not None:
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if len(sys.argv) >= 2 and Path(sys.argv[1]).is_file():
        AGNI_BIN = Path(sys.argv[1]).resolve(strict=True)
        if len(sys.argv) >= 3:
            WORK_ROOT = Path(sys.argv[2]).resolve()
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
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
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


if __name__ == "__main__":
    unittest.main(argv=_pop_cli_config())
