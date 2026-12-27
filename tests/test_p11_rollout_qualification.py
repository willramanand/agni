"""P11 Integrated Rollout, Pairwise Combinations & Downgrade/Re-Upgrade Qualification Suite.

Usage:
    python -I tests/test_p11_rollout_qualification.py <agni_exe> [<work_dir>]
    AGNI_BIN=/path/to/agni python -I tests/test_p11_rollout_qualification.py

Optional baseline binary for test_07_downgrade_and_reupgrade_cache_compat:
    AGNI_BASELINE_BIN env var or <repo>/build-p00-baseline/agni(.exe).
    Only test_07 skips when neither exists.
"""

from __future__ import annotations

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

REPO_ROOT = Path(__file__).resolve().parents[1]
EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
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
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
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
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        AGNI_BIN = Path(args.pop(0)).resolve(strict=True)
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args.pop(0)).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return [sys.argv[0], *args]


if __name__ == "__main__":
    unittest.main(argv=_pop_cli_config(), verbosity=2)
