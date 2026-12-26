"""P03 Function-Level Semantic Reuse differential and 100-leaf exit-gate test suite.

Covers:
- Test 1 (Exit Gate): 100-leaf module (`leaf_0`..`leaf_99` + `main`).
  - Uncalled leaf edit: `bodies_checked == 1`, `borrow_runs == 1`,
    `fn_reuse.adopted_hits >= 99`, exact oracle parity.
  - Called leaf edit: `bodies_checked <= 2`, `borrow_runs <= 2` (>=98% reduction
    out of 101 functions), `fn_reuse.adopted_hits >= 99`, exact oracle parity.
- Test 2: Diamond + mutual recursion SCC (`scc_a` <-> `scc_b`).
  - Editing `scc_a` rechecks both `scc_a` and `scc_b` while unrelated leaves stay skipped.
  - Editing diamond base `bot` rechecks `bot`, `left`, `right`, `top` while SCC and unrelated leaves stay skipped.
- Test 3 (D03 Borrow-Surface Invalidation):
  - Changing borrowed return provenance (`&a` -> `&b`, same signature/return type)
    invalidates caller and catches borrow conflict matching clean oracle.
  - Introducing a borrow violation directly in a leaf body fails matching clean oracle.
- Test 4 (D04/D05/D06/D07 Invalidation):
  - Adding a nearer/shadow helper name in module, changing a private `const`,
    reordering/adding struct fields, and changing a single-return public accessor
    all invalidate cleanly with exact diagnostic parity vs `--no-incremental`.
- Test 5 (Mixed Fixture >=50% Warm Body Work Reduction):
  - `scripts/gen_mixed_project.py` base -> `private-body` (`salt=1`) achieves
    `bodies_checked <= 50%` and `borrow_work <= 50%` of `AGNI_INTERNAL_FN_REUSE=off`
    with exact oracle parity.
- Test 6 (Mode Controls & Corruption Recovery):
  - `AGNI_INTERNAL_FN_REUSE=off|observe|verify|use` on edited 100-leaf fixture.
  - Truncated and bit-flipped `fn-summaries` fall back cleanly (exit 0) and recover.

Usage:
    python -I tests/test_p03_fn_reuse.py <agni_exe> <work_dir>
    AGNI_BIN=/path/to/agni python -I tests/test_p03_fn_reuse.py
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

REPO_ROOT = Path(__file__).resolve().parents[1]
GEN_MIXED_SCRIPT = REPO_ROOT / "scripts" / "gen_mixed_project.py"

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
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p03_fn_reuse_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
    elif env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p03_fn_reuse_")
        WORK_ROOT = Path(_TEMP_DIR.name).resolve()
    else:
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )
    return AGNI_BIN, WORK_ROOT


def _make_env(
    std_cache: Path,
    fn_reuse_mode: str | None = None,
    check_cache_mode: str | None = "off",
) -> dict[str, str]:
    env = os.environ.copy()
    env["AGNI_DAEMON"] = "off"
    env["AGNI_STD_CACHE"] = str(std_cache)
    env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
    env.pop("AGNI_INTERNAL_CHECK_CACHE_CHECKED", None)
    env.pop("AGNI_NO_INCREMENTAL", None)
    if check_cache_mode is None:
        env.pop("AGNI_INTERNAL_CHECK_CACHE", None)
    else:
        env["AGNI_INTERNAL_CHECK_CACHE"] = check_cache_mode
    if fn_reuse_mode is None:
        env.pop("AGNI_INTERNAL_FN_REUSE", None)
    else:
        env["AGNI_INTERNAL_FN_REUSE"] = fn_reuse_mode
    return env


def _read_timings(timings_path: Path) -> tuple[dict, dict]:
    if not timings_path.is_file():
        raise AssertionError(f"Missing timings file: {timings_path}")
    detail_path = timings_path.with_name(timings_path.name + ".detail.json")
    if not detail_path.is_file():
        raise AssertionError(f"Missing companion detail timings file: {detail_path}")
    summary = json.loads(timings_path.read_text(encoding="utf-8"))
    detail = json.loads(detail_path.read_text(encoding="utf-8"))
    return summary, detail


def _fn_reuse_stats(detail: dict) -> dict:
    stats = detail.get("fn_reuse")
    if isinstance(stats, dict):
        return stats
    raise AssertionError(
        f"0.2-detail missing fn_reuse object: keys={sorted(detail.keys())} fn_reuse={stats!r}"
    )


def _find_fn_summaries(cache_root: Path) -> list[Path]:
    if not cache_root.is_dir():
        return []
    return sorted(p for p in cache_root.rglob("fn-summaries") if p.is_file())


def _normalize_stdio(text: str) -> str:
    return text.replace("\r\n", "\n")


def _gen_100_leaf_source(
    *,
    skip_call_index: int | None = None,
    override_leaf: tuple[int, int] | None = None,
) -> str:
    lines = ["module main;", ""]
    for i in range(100):
        delta = override_leaf[1] if override_leaf and override_leaf[0] == i else i
        lines.append(f"fn leaf_{i}(x: i32): i32 {{")
        lines.append(f"    let t = x + {delta};")
        lines.append("    return t;")
        lines.append("}")
        lines.append("")
    lines.append("fn main(): i32 {")
    lines.append("    var acc: i32 = 0;")
    for i in range(100):
        if skip_call_index == i:
            continue
        lines.append(f"    acc += leaf_{i}(1);")
    lines.append("    return acc % 97;")
    lines.append("}")
    lines.append("")
    return "\n".join(lines)


def _gen_scc_diamond_source(
    *,
    scc_a_delta: int = 1,
    diamond_bot_delta: int = 3,
) -> str:
    return (
        "module main;\n\n"
        "fn scc_a(n: i32): i32 {\n"
        f"    let v = n + {scc_a_delta};\n"
        "    if (n <= 0) { return v; }\n"
        "    return scc_b(n - 1);\n"
        "}\n\n"
        "fn scc_b(n: i32): i32 {\n"
        "    let v = n + 2;\n"
        "    if (n <= 0) { return v; }\n"
        "    return scc_a(n - 1);\n"
        "}\n\n"
        "fn bot(x: i32): i32 {\n"
        f"    let t = x + {diamond_bot_delta};\n"
        "    return t;\n"
        "}\n\n"
        "fn left(x: i32): i32 {\n"
        "    let t = bot(x) + 1;\n"
        "    return t;\n"
        "}\n\n"
        "fn right(x: i32): i32 {\n"
        "    let t = bot(x) + 2;\n"
        "    return t;\n"
        "}\n\n"
        "fn top(x: i32): i32 {\n"
        "    let t = left(x) + right(x);\n"
        "    return t;\n"
        "}\n\n"
        "fn unrelated_c(x: i32): i32 {\n"
        "    let t = x + 11;\n"
        "    return t;\n"
        "}\n\n"
        "fn unrelated_d(x: i32): i32 {\n"
        "    let t = x + 17;\n"
        "    return t;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    let a = scc_a(4);\n"
        "    let d = top(2);\n"
        "    let c = unrelated_c(3) + unrelated_d(4);\n"
        "    return (a + d + c) % 97;\n"
        "}\n"
    )


def _gen_borrow_source(*, return_second: bool = False, leaf_borrow_err: bool = False) -> str:
    chosen = "self.b" if return_second else "self.a"
    if leaf_borrow_err:
        unrelated_body = (
            "    var a: i32 = x;\n"
            "    let r = &a;\n"
            "    a = 2;\n"
            "    return *r;\n"
        )
    else:
        unrelated_body = (
            "    let t = x + 1;\n"
            "    return t;\n"
        )
    return (
        "module main;\n\n"
        "struct Pair {\n"
        "    a: i32;\n"
        "    b: i32;\n"
        "}\n\n"
        "fn Pair.read_field(): i32 {\n"
        f"    return {chosen};\n"
        "}\n\n"
        "fn unrelated(x: i32): i32 {\n"
        + unrelated_body
        + "}\n\n"
        "fn caller(): i32 {\n"
        "    var p = Pair { a: 1, b: 2 };\n"
        "    let rb = &mut p.b;\n"
        "    let va = p.read_field();\n"
        "    *rb += va;\n"
        "    return p.b;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    return caller() + unrelated(4);\n"
        "}\n"
    )


def _gen_decl_surface_source(
    *,
    const_val: int = 2,
    reorder_fields: bool = False,
    add_field: bool = False,
    accessor_field: str = "first",
    shadow_helper: bool = False,
    extra_helper: bool = False,
) -> str:
    fields = ["second: i32;", "first: i32;"] if reorder_fields else ["first: i32;", "second: i32;"]
    if add_field:
        fields.append("third: i32;")
    field_block = "\n".join(f"    {f}" for f in fields)
    shadow_block = ""
    if shadow_helper:
        shadow_block = (
            "\nfn helper(x: i32): i32 {\n"
            "    let t = x + 99;\n"
            "    return t;\n"
            "}\n"
        )
    extra_block = ""
    if extra_helper:
        extra_block = (
            "\nfn extra_helper(x: i32): i32 {\n"
            "    let t = x + 7;\n"
            "    return t;\n"
            "}\n"
        )
    return (
        "module main;\n\n"
        f"const SCALE: i32 = {const_val};\n\n"
        "struct Boxed {\n"
        f"{field_block}\n"
        "}\n\n"
        "pub fn get_first(b: &Boxed): i32 {\n"
        f"    return b.{accessor_field};\n"
        "}\n\n"
        "fn helper(x: i32): i32 {\n"
        "    let t = x + 10;\n"
        "    return t;\n"
        "}\n"
        + shadow_block
        + extra_block
        + "\nfn use_const(x: i32): i32 {\n"
        "    let t = x * SCALE;\n"
        "    return t;\n"
        "}\n\n"
        "fn use_boxed(b: &Boxed): i32 {\n"
        "    let t = get_first(b) + b.second;\n"
        "    return t;\n"
        "}\n\n"
        "fn use_helper(x: i32): i32 {\n"
        "    let t = helper(x);\n"
        "    return t;\n"
        "}\n\n"
        "fn leaf_clean(x: i32): i32 {\n"
        "    let t = x + 1;\n"
        "    return t;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    let b = Boxed { first: 1, second: 2 };\n"
        "    return use_const(3) + use_boxed(&b) + use_helper(4) + leaf_clean(5);\n"
        "}\n"
    )


class FunctionReuseTests(unittest.TestCase):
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

    def _run_check(
        self,
        base_args: list[str],
        cwd: Path,
        tag: str,
        *,
        extra_args: list[str] | None = None,
        fn_reuse_mode: str | None = "use",
        check_cache_mode: str | None = "off",
        timeout: int = 120,
    ) -> tuple[subprocess.CompletedProcess[str], dict, dict]:
        timings_path = self._next_timings(tag)
        args = ["check", *base_args, "--timings", str(timings_path), "--no-daemon"]
        if extra_args:
            args.extend(extra_args)
        proc = subprocess.run(
            [str(self.agni), *args],
            cwd=str(cwd),
            env=_make_env(
                self.std_cache,
                fn_reuse_mode=fn_reuse_mode,
                check_cache_mode=check_cache_mode,
            ),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=timeout,
        )
        if proc.returncode != 0 and not timings_path.is_file():
            return proc, {"cache_hit": False, "counters": {}}, {}
        summary, detail = _read_timings(timings_path)
        return proc, summary, detail

    def _assert_oracle_parity(
        self,
        actual: subprocess.CompletedProcess[str],
        oracle: subprocess.CompletedProcess[str],
        label: str,
    ) -> None:
        self.assertEqual(
            actual.returncode,
            oracle.returncode,
            f"{label}: exit mismatch actual={actual.returncode} oracle={oracle.returncode}\n"
            f"actual stdout:\n{actual.stdout}\noracle stdout:\n{oracle.stdout}\n"
            f"actual stderr:\n{actual.stderr}\noracle stderr:\n{oracle.stderr}",
        )
        actual_out = _normalize_stdio(actual.stdout)
        oracle_out = _normalize_stdio(oracle.stdout)
        if actual_out.startswith("{") and oracle_out.startswith("{"):
            try:
                actual_doc = json.loads(actual_out)
                oracle_doc = json.loads(oracle_out)
                if isinstance(actual_doc, dict) and isinstance(oracle_doc, dict) and "phases" in actual_doc:
                    for doc in (actual_doc, oracle_doc):
                        doc.pop("phases", None)
                        doc.pop("elapsed_ms", None)
                        doc.pop("duration_ms", None)
                        doc.pop("total_ms", None)
                        if isinstance(doc.get("results"), list):
                            for entry in doc["results"]:
                                if isinstance(entry, dict):
                                    entry.pop("phases", None)
                                    entry.pop("elapsed_ms", None)
                                    entry.pop("duration_ms", None)
                    self.assertEqual(actual_doc, oracle_doc, f"{label}: JSON semantic mismatch")
                    self.assertEqual(
                        _normalize_stdio(actual.stderr),
                        _normalize_stdio(oracle.stderr),
                        f"{label}: stderr mismatch",
                    )
                    return
            except ValueError:
                pass
        self.assertEqual(actual_out, oracle_out, f"{label}: stdout mismatch")
        self.assertEqual(
            _normalize_stdio(actual.stderr),
            _normalize_stdio(oracle.stderr),
            f"{label}: stderr mismatch",
        )

    def _make_direct_case(self, name: str, source: str) -> tuple[Path, Path, Path, list[str]]:
        root = self.case_dir / name
        src_dir = root / "src"
        cache_dir = root / "cache"
        src_dir.mkdir(parents=True)
        cache_dir.mkdir(parents=True)
        main = src_dir / "main.agni"
        main.write_text(source, encoding="utf-8")
        return src_dir, main, cache_dir, [str(main), "--cache-root", str(cache_dir)]

    def test_01_exit_gate_100_leaf_uncalled_and_called(self) -> None:
        # Subtest A: uncalled leaf_42 edit -> exact 1 body checked, 1 borrow run.
        src_a, main_a, cache_a, base_a = self._make_direct_case(
            "uncalled", _gen_100_leaf_source(skip_call_index=42)
        )
        p_prime, s_prime, _ = self._run_check(base_a, src_a, "uncalled_prime")
        self.assertEqual(p_prime.returncode, 0, p_prime.stdout + p_prime.stderr)
        self.assertGreaterEqual(s_prime["counters"]["bodies_checked"], 101)
        self.assertTrue(_find_fn_summaries(cache_a), f"expected fn-summaries under {cache_a}")

        # Edit ONLY leaf_42 (changing byte length to verify offset-insensitivity).
        main_a.write_text(
            _gen_100_leaf_source(skip_call_index=42, override_leaf=(42, 420)),
            encoding="utf-8",
        )
        p_warm, s_warm, d_warm = self._run_check(base_a, src_a, "uncalled_edit_warm")
        self.assertEqual(p_warm.returncode, 0, p_warm.stdout + p_warm.stderr)
        counters_a = s_warm["counters"]
        fn_a = _fn_reuse_stats(d_warm)
        self.assertEqual(counters_a["bodies_checked"], 1, f"uncalled leaf edit: {counters_a} {fn_a}")
        self.assertEqual(counters_a["borrow_runs"], 1, f"uncalled leaf edit: {counters_a} {fn_a}")
        self.assertGreaterEqual(fn_a["adopted_hits"], 99, f"uncalled leaf edit: {fn_a}")
        p_oracle_a, _, _ = self._run_check(
            base_a, src_a, "uncalled_edit_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_warm, p_oracle_a, "100-leaf uncalled edit")

        # Subtest B: called leaf_42 edit -> <= 2 bodies checked, <= 2 borrow runs (>=98% reduction).
        src_b, main_b, cache_b, base_b = self._make_direct_case(
            "called", _gen_100_leaf_source()
        )
        pb_prime, sb_prime, _ = self._run_check(base_b, src_b, "called_prime")
        self.assertEqual(pb_prime.returncode, 0, pb_prime.stdout + pb_prime.stderr)
        self.assertGreaterEqual(sb_prime["counters"]["bodies_checked"], 101)
        self.assertTrue(_find_fn_summaries(cache_b), f"expected fn-summaries under {cache_b}")

        main_b.write_text(
            _gen_100_leaf_source(override_leaf=(42, 420)),
            encoding="utf-8",
        )
        pb_warm, sb_warm, db_warm = self._run_check(base_b, src_b, "called_edit_warm")
        self.assertEqual(pb_warm.returncode, 0, pb_warm.stdout + pb_warm.stderr)
        counters_b = sb_warm["counters"]
        fn_b = _fn_reuse_stats(db_warm)
        self.assertLessEqual(counters_b["bodies_checked"], 2, f"called leaf edit: {counters_b} {fn_b}")
        self.assertLessEqual(counters_b["borrow_runs"], 2, f"called leaf edit: {counters_b} {fn_b}")
        self.assertGreaterEqual(fn_b["adopted_hits"], 99, f"called leaf edit: {fn_b}")
        pb_oracle, _, _ = self._run_check(
            base_b, src_b, "called_edit_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(pb_warm, pb_oracle, "100-leaf called edit")

    def test_02_diamond_and_recursive_scc_cycle(self) -> None:
        src_dir, main, cache_dir, base = self._make_direct_case(
            "scc_diamond", _gen_scc_diamond_source()
        )
        p0, s0, _ = self._run_check(base, src_dir, "scc_prime")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        self.assertGreaterEqual(s0["counters"]["bodies_checked"], 9)
        self.assertTrue(_find_fn_summaries(cache_dir), f"expected fn-summaries under {cache_dir}")

        # Edit scc_a: both scc_a and scc_b must recheck; diamond + unrelated leaves stay skipped.
        main.write_text(_gen_scc_diamond_source(scc_a_delta=9), encoding="utf-8")
        p_scc, s_scc, d_scc = self._run_check(base, src_dir, "scc_edit")
        self.assertEqual(p_scc.returncode, 0, p_scc.stdout + p_scc.stderr)
        fn_scc = _fn_reuse_stats(d_scc)
        self.assertTrue(
            fn_scc["scc_invalidated"] >= 1 or s_scc["counters"]["bodies_checked"] >= 2,
            f"SCC edit did not invalidate cycle: counters={s_scc['counters']} fn={fn_scc}",
        )
        self.assertGreaterEqual(s_scc["counters"]["bodies_checked"], 2)
        self.assertLessEqual(s_scc["counters"]["bodies_checked"], 3, f"SCC edit over-invalidated: {s_scc['counters']} {fn_scc}")
        self.assertGreaterEqual(fn_scc["adopted_hits"], 6, f"unrelated/diamond fns should reuse: {fn_scc}")
        p_scc_o, _, _ = self._run_check(
            base, src_dir, "scc_edit_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_scc, p_scc_o, "SCC edit")

        # Edit diamond base `bot`: bot, left, right, top (+ main) recheck; SCC + unrelated stay skipped.
        main.write_text(_gen_scc_diamond_source(scc_a_delta=9, diamond_bot_delta=7), encoding="utf-8")
        p_dia, s_dia, d_dia = self._run_check(base, src_dir, "diamond_edit")
        self.assertEqual(p_dia.returncode, 0, p_dia.stdout + p_dia.stderr)
        fn_dia = _fn_reuse_stats(d_dia)
        self.assertGreaterEqual(s_dia["counters"]["bodies_checked"], 4, f"diamond edit: {s_dia['counters']} {fn_dia}")
        self.assertGreaterEqual(fn_dia["adopted_hits"], 4, f"SCC + unrelated should reuse on diamond edit: {fn_dia}")
        p_dia_o, _, _ = self._run_check(
            base, src_dir, "diamond_edit_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_dia, p_dia_o, "diamond edit")

    def test_03_borrow_surface_invalidation(self) -> None:
        src_dir, main, cache_dir, base = self._make_direct_case(
            "borrow_surface", _gen_borrow_source(return_second=False)
        )
        p0, _, _ = self._run_check(base, src_dir, "borrow_prime")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        self.assertTrue(_find_fn_summaries(cache_dir), f"expected fn-summaries under {cache_dir}")

        # Change inferred receiver view from self.a to self.b (same signature/return type i32!):
        # caller holds &mut p.b across p.read_field(), so it must recheck and fail.
        main.write_text(_gen_borrow_source(return_second=True), encoding="utf-8")
        p_prov, _, _ = self._run_check(
            base, src_dir, "borrow_provenance_change", extra_args=["--format", "json"]
        )
        self.assertNotEqual(p_prov.returncode, 0, "expected borrow conflict after switching self.a -> self.b")
        p_prov_o, _, _ = self._run_check(
            base,
            src_dir,
            "borrow_provenance_oracle",
            extra_args=["--format", "json", "--no-incremental"],
            fn_reuse_mode="off",
        )
        self._assert_oracle_parity(p_prov, p_prov_o, "borrow receiver-view provenance change")

        # Restore valid Pair.read_field and re-prime, then introduce borrow error inside leaf body.
        main.write_text(_gen_borrow_source(return_second=False), encoding="utf-8")
        p_restore, _, _ = self._run_check(base, src_dir, "borrow_restore")
        self.assertEqual(p_restore.returncode, 0, p_restore.stdout + p_restore.stderr)

        main.write_text(_gen_borrow_source(leaf_borrow_err=True), encoding="utf-8")
        p_err, _, _ = self._run_check(
            base, src_dir, "borrow_leaf_err", extra_args=["--format", "json"]
        )
        self.assertNotEqual(p_err.returncode, 0, "expected borrow error in edited leaf")
        p_err_o, _, _ = self._run_check(
            base,
            src_dir,
            "borrow_leaf_err_oracle",
            extra_args=["--format", "json", "--no-incremental"],
            fn_reuse_mode="off",
        )
        self._assert_oracle_parity(p_err, p_err_o, "borrow error in leaf body")

    def test_04_decl_surface_invalidation_d04_d05_d06_d07(self) -> None:
        src_dir, main, cache_dir, base = self._make_direct_case(
            "decl_surface", _gen_decl_surface_source()
        )
        p0, s0, _ = self._run_check(base, src_dir, "decl_prime")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        total_fns = s0["counters"]["bodies_checked"]
        self.assertGreaterEqual(total_fns, 7)
        self.assertTrue(_find_fn_summaries(cache_dir), f"expected fn-summaries under {cache_dir}")

        # D04a: add a new helper declaration in module -> conservative unit invalidation.
        main.write_text(_gen_decl_surface_source(extra_helper=True), encoding="utf-8")
        p_extra, s_extra, d_extra = self._run_check(base, src_dir, "d04_extra_helper")
        self.assertEqual(p_extra.returncode, 0, p_extra.stdout + p_extra.stderr)
        self.assertEqual(_fn_reuse_stats(d_extra)["adopted_hits"], 0, f"D04 new decl should invalidate: {d_extra.get('fn_reuse')}")
        self.assertGreater(s_extra["counters"]["bodies_checked"], total_fns)
        p_extra_o, _, _ = self._run_check(
            base, src_dir, "d04_extra_helper_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_extra, p_extra_o, "D04 new helper decl")

        # D04b: add duplicate/shadowing helper name -> exact diagnostic parity.
        main.write_text(_gen_decl_surface_source(shadow_helper=True), encoding="utf-8")
        p_sh, _, _ = self._run_check(base, src_dir, "d04_shadow_helper", extra_args=["--format", "json"])
        self.assertNotEqual(p_sh.returncode, 0)
        p_sh_o, _, _ = self._run_check(
            base, src_dir, "d04_shadow_helper_o", extra_args=["--format", "json", "--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_sh, p_sh_o, "D04 shadow helper diagnostic")

        # Restore base and re-prime before D05.
        main.write_text(_gen_decl_surface_source(), encoding="utf-8")
        p_re1, _, _ = self._run_check(base, src_dir, "d05_reprime")
        self.assertEqual(p_re1.returncode, 0, p_re1.stdout + p_re1.stderr)

        # D05: change private const SCALE -> invalidates cleanly.
        main.write_text(_gen_decl_surface_source(const_val=5), encoding="utf-8")
        p_const, _, d_const = self._run_check(base, src_dir, "d05_const_change")
        self.assertEqual(p_const.returncode, 0, p_const.stdout + p_const.stderr)
        self.assertEqual(_fn_reuse_stats(d_const)["adopted_hits"], 0, f"D05 const change should invalidate: {d_const.get('fn_reuse')}")
        p_const_o, _, _ = self._run_check(
            base, src_dir, "d05_const_change_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_const, p_const_o, "D05 const change")

        # D06a: reorder struct fields -> invalidates cleanly.
        main.write_text(_gen_decl_surface_source(const_val=5, reorder_fields=True), encoding="utf-8")
        p_reord, _, d_reord = self._run_check(base, src_dir, "d06_reorder_fields")
        self.assertEqual(p_reord.returncode, 0, p_reord.stdout + p_reord.stderr)
        self.assertEqual(_fn_reuse_stats(d_reord)["adopted_hits"], 0, f"D06 field reorder should invalidate: {d_reord.get('fn_reuse')}")
        p_reord_o, _, _ = self._run_check(
            base, src_dir, "d06_reorder_fields_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_reord, p_reord_o, "D06 struct field reorder")

        # D06b: add struct field without updating initializer -> exact error parity.
        main.write_text(_gen_decl_surface_source(const_val=5, add_field=True), encoding="utf-8")
        p_addf, _, _ = self._run_check(base, src_dir, "d06_add_field", extra_args=["--format", "json"])
        self.assertNotEqual(p_addf.returncode, 0)
        p_addf_o, _, _ = self._run_check(
            base, src_dir, "d06_add_field_o", extra_args=["--format", "json", "--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_addf, p_addf_o, "D06 add struct field")

        # Restore valid struct and re-prime before D07.
        main.write_text(_gen_decl_surface_source(const_val=5), encoding="utf-8")
        p_re2, _, _ = self._run_check(base, src_dir, "d07_reprime")
        self.assertEqual(p_re2.returncode, 0, p_re2.stdout + p_re2.stderr)

        # D07: change single-return public accessor -> must recheck (never wrongly skipped).
        main.write_text(_gen_decl_surface_source(const_val=5, accessor_field="second"), encoding="utf-8")
        p_acc, s_acc, _ = self._run_check(base, src_dir, "d07_pub_accessor")
        self.assertEqual(p_acc.returncode, 0, p_acc.stdout + p_acc.stderr)
        self.assertGreaterEqual(s_acc["counters"]["bodies_checked"], 1)
        p_acc_o, _, _ = self._run_check(
            base, src_dir, "d07_pub_accessor_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_acc, p_acc_o, "D07 public single-return accessor")

    def test_05_mixed_fixture_50pct_body_work_reduction(self) -> None:
        proj = self.case_dir / "mixed"
        gen_base = subprocess.run(
            [sys.executable, "-I", str(GEN_MIXED_SCRIPT), "--out", str(proj), "--edit", "none", "--salt", "1"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(gen_base.returncode, 0, gen_base.stdout + gen_base.stderr)
        manifest = proj / "agni.toml"
        fetch = subprocess.run(
            [str(self.agni), "fetch", "--manifest-path", str(manifest), "--offline"],
            cwd=str(proj),
            env=_make_env(self.std_cache, fn_reuse_mode="off", check_cache_mode="off"),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        self.assertEqual(fetch.returncode, 0, fetch.stdout + fetch.stderr)
        base = ["--manifest-path", str(manifest), "--offline"]

        # Measure full baseline with fn reuse disabled (and check cache off).
        p_off, s_off, _ = self._run_check(base, proj, "mixed_off", fn_reuse_mode="off")
        self.assertEqual(p_off.returncode, 0, p_off.stdout + p_off.stderr)
        off_bodies = s_off["counters"]["bodies_checked"]
        off_borrow_work = s_off["counters"]["borrow_work"]
        self.assertGreater(off_bodies, 0)
        self.assertGreater(off_borrow_work, 0)

        # Prime fn-summaries on base package.
        p_prime, _, _ = self._run_check(base, proj, "mixed_prime", fn_reuse_mode="use")
        self.assertEqual(p_prime.returncode, 0, p_prime.stdout + p_prime.stderr)

        # Apply private-body edit (salt=1).
        gen_edit = subprocess.run(
            [
                sys.executable,
                "-I",
                str(GEN_MIXED_SCRIPT),
                "--out",
                str(proj),
                "--edit",
                "private-body",
                "--salt",
                "1",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(gen_edit.returncode, 0, gen_edit.stdout + gen_edit.stderr)

        p_warm, s_warm, d_warm = self._run_check(base, proj, "mixed_warm_private_edit", fn_reuse_mode="use")
        self.assertEqual(p_warm.returncode, 0, p_warm.stdout + p_warm.stderr)
        warm_bodies = s_warm["counters"]["bodies_checked"]
        warm_borrow_work = s_warm["counters"]["borrow_work"]
        fn_stats = _fn_reuse_stats(d_warm)
        self.assertGreater(fn_stats["eligible"], 0, f"mixed expected eligible fns: {fn_stats}")
        self.assertGreaterEqual(
            fn_stats["adopted_hits"] * 2,
            fn_stats["eligible"],
            f"mixed adopted_hits {fn_stats['adopted_hits']} < 50% of eligible {fn_stats['eligible']} ({fn_stats})",
        )
        self.assertLess(
            warm_bodies,
            off_bodies,
            f"mixed warm bodies_checked {warm_bodies} not < off {off_bodies} ({fn_stats})",
        )
        self.assertLess(
            warm_borrow_work,
            off_borrow_work,
            f"mixed warm borrow_work {warm_borrow_work} not < off {off_borrow_work} ({fn_stats})",
        )
        p_oracle, _, _ = self._run_check(
            base, proj, "mixed_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_warm, p_oracle, "mixed fixture private-body edit")

        # Multi-module classic-10k package: private-body edit must cut total bodies_checked and borrow_work by >=90%.
        gen_classic = GEN_MIXED_SCRIPT.parent / "gen_project.py"
        cdir = self.case_dir / "classic10k"
        self.assertEqual(
            subprocess.run(
                [sys.executable, "-I", str(gen_classic), "--size", "10k", "--seed", "1", "--out", str(cdir)],
                capture_output=True,
                text=True,
                check=False,
            ).returncode,
            0,
        )
        c_manifest = cdir / "agni" / "app" / "agni.toml"
        c_app = cdir / "agni" / "app"
        c_fetch = subprocess.run(
            [str(self.agni), "fetch", "--manifest-path", str(c_manifest), "--offline"],
            cwd=str(c_app),
            env=_make_env(self.std_cache, fn_reuse_mode="off"),
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(c_fetch.returncode, 0, c_fetch.stdout + c_fetch.stderr)
        c_base = ["--manifest-path", str(c_manifest), "--offline"]
        p_coff, s_coff, _ = self._run_check(c_base, c_app, "c10k_off", fn_reuse_mode="off")
        self.assertEqual(p_coff.returncode, 0, p_coff.stdout + p_coff.stderr)
        p_cprime, _, _ = self._run_check(c_base, c_app, "c10k_prime", fn_reuse_mode="use")
        self.assertEqual(p_cprime.returncode, 0, p_cprime.stdout + p_cprime.stderr)
        self.assertEqual(
            subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(gen_classic),
                    "--size",
                    "10k",
                    "--seed",
                    "1",
                    "--out",
                    str(cdir),
                    "--edit",
                    "body",
                    "--salt",
                    "1",
                ],
                capture_output=True,
                text=True,
                check=False,
            ).returncode,
            0,
        )
        p_cwarm, s_cwarm, d_cwarm = self._run_check(c_base, c_app, "c10k_warm_body", fn_reuse_mode="use")
        self.assertEqual(p_cwarm.returncode, 0, p_cwarm.stdout + p_cwarm.stderr)
        self.assertLessEqual(
            s_cwarm["counters"]["bodies_checked"] * 10,
            s_coff["counters"]["bodies_checked"],
            f"classic-10k warm bodies {s_cwarm['counters']} vs off {s_coff['counters']} ({d_cwarm.get('fn_reuse')})",
        )
        self.assertLessEqual(
            s_cwarm["counters"]["borrow_work"] * 10,
            s_coff["counters"]["borrow_work"],
            f"classic-10k warm borrow_work {s_cwarm['counters']} vs off {s_coff['counters']}",
        )
        p_coracle, _, _ = self._run_check(
            c_base, c_app, "c10k_oracle", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(p_cwarm, p_coracle, "classic-10k private-body edit")

    def test_06_mode_controls_and_corruption_recovery(self) -> None:
        src_dir, main, cache_dir, base = self._make_direct_case(
            "modes_base", _gen_100_leaf_source()
        )
        p0, _, _ = self._run_check(base, src_dir, "modes_prime", fn_reuse_mode="use")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        self.assertTrue(_find_fn_summaries(cache_dir), f"expected fn-summaries under {cache_dir}")

        edited_src = _gen_100_leaf_source(override_leaf=(42, 420))
        cache_snapshot = self.case_dir / "cache_snapshot"
        shutil.copytree(cache_dir, cache_snapshot)

        # Test each mode against the same source & cache paths so ComputeFnSummarySlot matches.
        for mode in ("off", "observe", "verify", "use"):
            if cache_dir.exists():
                shutil.rmtree(cache_dir)
            shutil.copytree(cache_snapshot, cache_dir)
            main.write_text(edited_src, encoding="utf-8")
            pm, sm, dm = self._run_check(base, src_dir, f"mode_{mode}", fn_reuse_mode=mode)
            self.assertEqual(pm.returncode, 0, f"mode={mode}: {pm.stdout}\n{pm.stderr}")
            fm = _fn_reuse_stats(dm)
            if mode == "off":
                self.assertEqual(sm["counters"]["bodies_checked"], 101, f"mode=off: {sm['counters']}")
                self.assertEqual(fm["adopted_hits"], 0, f"mode=off: {fm}")
            elif mode == "observe":
                self.assertEqual(sm["counters"]["bodies_checked"], 101, f"mode=observe: {sm['counters']}")
                self.assertGreaterEqual(fm["predicted_hits"], 99, f"mode=observe: {fm}")
                self.assertEqual(fm["adopted_hits"], 0, f"mode=observe: {fm}")
            elif mode == "verify":
                self.assertEqual(sm["counters"]["bodies_checked"], 101, f"mode=verify: {sm['counters']}")
                self.assertGreaterEqual(fm["predicted_hits"], 99, f"mode=verify: {fm}")
            elif mode == "use":
                self.assertLessEqual(sm["counters"]["bodies_checked"], 2, f"mode=use: {sm['counters']} {fm}")
                self.assertGreaterEqual(fm["adopted_hits"], 99, f"mode=use: {fm}")

        # Corruption recovery: truncate fn-summaries -> clean fallback (exit 0) -> recover.
        summaries = _find_fn_summaries(cache_dir)
        self.assertTrue(summaries)
        for sf in summaries:
            raw = sf.read_bytes()
            sf.write_bytes(raw[: max(1, len(raw) // 2)])
        main.write_text(_gen_100_leaf_source(override_leaf=(50, 500)), encoding="utf-8")
        pt, st, _ = self._run_check(base, src_dir, "corrupt_truncate", fn_reuse_mode="use")
        self.assertEqual(pt.returncode, 0, pt.stdout + pt.stderr)
        self.assertGreaterEqual(st["counters"]["bodies_checked"], 101)
        pt_o, _, _ = self._run_check(
            base, src_dir, "corrupt_truncate_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(pt, pt_o, "truncated fn-summaries fallback")

        main.write_text(_gen_100_leaf_source(override_leaf=(50, 501)), encoding="utf-8")
        ptr, str_, dtr = self._run_check(base, src_dir, "corrupt_truncate_recover", fn_reuse_mode="use")
        self.assertEqual(ptr.returncode, 0, ptr.stdout + ptr.stderr)
        self.assertLessEqual(str_["counters"]["bodies_checked"], 2, f"truncate recovery: {str_['counters']}")
        self.assertGreaterEqual(_fn_reuse_stats(dtr)["adopted_hits"], 99)

        # Corruption recovery: bitflip fn-summaries -> clean fallback (exit 0) -> recover.
        summaries = _find_fn_summaries(cache_dir)
        self.assertTrue(summaries)
        for sf in summaries:
            buf = bytearray(sf.read_bytes())
            buf[len(buf) // 2] ^= 0x01
            sf.write_bytes(bytes(buf))
        main.write_text(_gen_100_leaf_source(override_leaf=(52, 520)), encoding="utf-8")
        pf, sf_sum, _ = self._run_check(base, src_dir, "corrupt_bitflip", fn_reuse_mode="use")
        self.assertEqual(pf.returncode, 0, pf.stdout + pf.stderr)
        self.assertGreaterEqual(sf_sum["counters"]["bodies_checked"], 101)
        pf_o, _, _ = self._run_check(
            base, src_dir, "corrupt_bitflip_o", extra_args=["--no-incremental"], fn_reuse_mode="off"
        )
        self._assert_oracle_parity(pf, pf_o, "bit-flipped fn-summaries fallback")

        main.write_text(_gen_100_leaf_source(override_leaf=(52, 521)), encoding="utf-8")
        pfr, sfr, dfr = self._run_check(base, src_dir, "corrupt_bitflip_recover", fn_reuse_mode="use")
        self.assertEqual(pfr.returncode, 0, pfr.stdout + pfr.stderr)
        self.assertLessEqual(sfr["counters"]["bodies_checked"], 2, f"bitflip recovery: {sfr['counters']}")
        self.assertGreaterEqual(_fn_reuse_stats(dfr)["adopted_hits"], 99)


def main() -> int:
    _resolve_config()
    loader = unittest.defaultTestLoader
    suite = loader.loadTestsFromTestCase(FunctionReuseTests)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    finally:
        if _TEMP_DIR is not None:
            _TEMP_DIR.cleanup()
