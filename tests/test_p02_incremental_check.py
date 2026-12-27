"""P02 Incremental Check differential and adversarial test suite.

Covers both direct-file (`agni check main.agni --cache-root ...`) and package
(`agni check --manifest-path ... --offline --no-daemon`) modes:
- D01: Clean repeat hit (0 bodies checked, 0 borrow runs, 0 CGUs built,
  `check_exact_hits >= 1` in 0.2-detail), text <-> `--format json` switch with
  byte-for-byte oracle parity, and bypass flags (`--emit-deps`, `--emit-layout`,
  `--lint`).
- D09: Input invalidation on same-size content edit (with restored mtime),
  same-size valid->invalid edit, shadow module (`std/io.agni` E0116 in direct
  mode; local `src/dep.agni` E0113 in package mode), renamed file, modified
  imported dependency (same-size + restored mtime), and target/feature changes.
- Drill 10: Warnings (`@deprecated` W0937 without `--lint`), `--deny-warnings`,
  syntax/type errors (non-cached), and repair back to clean repeat hit.
- Drill 11/12: Truncated and bit-flipped `check-cache-1/.../check-manifest` safe
  recovery, plus `check` <-> `build` cache isolation with executable run.
- Mode switches: `AGNI_INTERNAL_CHECK_CACHE=off|observe|verify|use`.

Usage:
    python -I tests/test_p02_incremental_check.py <agni_exe> <work_dir>
    AGNI_BIN=/path/to/agni python -I tests/test_p02_incremental_check.py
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
ALT_TARGET = "linux-x64" if os.name == "nt" else "windows-x64"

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
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p02_inc_check_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
    elif env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p02_inc_check_")
        WORK_ROOT = Path(_TEMP_DIR.name).resolve()
    else:
        raise RuntimeError(
            "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
        )
    return AGNI_BIN, WORK_ROOT


def _make_env(std_cache: Path, check_mode: str | None = None) -> dict[str, str]:
    env = os.environ.copy()
    env["AGNI_DAEMON"] = "off"
    env["AGNI_STD_CACHE"] = str(std_cache)
    env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
    env["AGNI_INTERNAL_FN_REUSE"] = "off"
    env.pop("AGNI_INTERNAL_CHECK_CACHE_CHECKED", None)
    env.pop("AGNI_NO_INCREMENTAL", None)
    if check_mode is None:
        env.pop("AGNI_INTERNAL_CHECK_CACHE", None)
    else:
        env["AGNI_INTERNAL_CHECK_CACHE"] = check_mode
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


def _check_exact_hits(detail: dict) -> int:
    check_cache = detail.get("check_cache")
    if isinstance(check_cache, dict) and "exact_hits" in check_cache:
        return int(check_cache["exact_hits"])
    raise AssertionError(
        f"0.2-detail missing check_cache.exact_hits: keys={sorted(detail.keys())} "
        f"check_cache={check_cache!r}"
    )


def _find_check_manifests(cache_root: Path) -> list[Path]:
    check_ns = cache_root / "check-cache-1"
    if not check_ns.is_dir():
        return []
    return sorted(p for p in check_ns.rglob("check-manifest") if p.is_file())


def _restore_same_size_edit(path: Path, old: str, new: str) -> None:
    if len(old.encode("utf-8")) != len(new.encode("utf-8")):
        raise ValueError(f"Expected equal byte length: {old!r} vs {new!r}")
    stat = path.stat()
    orig_text = path.read_text(encoding="utf-8")
    if old not in orig_text:
        raise AssertionError(f"Pattern {old!r} not found in {path}")
    updated = orig_text.replace(old, new, 1)
    assert len(updated.encode("utf-8")) == len(orig_text.encode("utf-8"))
    path.write_text(updated, encoding="utf-8")
    os.utime(path, ns=(stat.st_atime_ns, stat.st_mtime_ns))


def _normalize_stdio(text: str) -> str:
    return text.replace("\r\n", "\n")


class IncrementalCheckTestBase(unittest.TestCase):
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

    def _run_cmd(
        self,
        args: list[str],
        cwd: Path,
        check_mode: str | None = None,
        timeout: int = 120,
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.agni), *args],
            cwd=str(cwd),
            env=_make_env(self.std_cache, check_mode=check_mode),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=timeout,
        )

    def _run_check(
        self,
        base_args: list[str],
        cwd: Path,
        tag: str,
        extra_args: list[str] | None = None,
        check_mode: str | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict, dict]:
        timings_path = self._next_timings(tag)
        args = ["check", *base_args, "--timings", str(timings_path), "--no-daemon"]
        if extra_args:
            args.extend(extra_args)
        proc = self._run_cmd(args, cwd=cwd, check_mode=check_mode)
        if proc.returncode != 0 and not timings_path.is_file():
            return proc, {"cache_hit": False, "counters": {}}, {}
        summary, detail = _read_timings(timings_path)
        return proc, summary, detail

    def _assert_warm_hit(
        self,
        proc: subprocess.CompletedProcess[str],
        summary: dict,
        detail: dict,
        label: str,
    ) -> None:
        self.assertEqual(
            proc.returncode,
            0,
            f"{label}: expected exit 0\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
        )
        self.assertTrue(summary.get("cache_hit"), f"{label}: expected cache_hit=True, got {summary}")
        counters = summary["counters"]
        self.assertEqual(counters.get("bodies_checked"), 0, f"{label}: {counters}")
        self.assertEqual(counters.get("borrow_runs"), 0, f"{label}: {counters}")
        self.assertEqual(counters.get("cgus_built"), 0, f"{label}: {counters}")
        self.assertGreaterEqual(_check_exact_hits(detail), 1, f"{label}: {detail.get('check_cache')}")

    def _assert_miss(self, summary: dict, label: str) -> None:
        self.assertFalse(summary.get("cache_hit"), f"{label}: expected cache_hit=False, got {summary}")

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


def _write_direct_project(base: Path) -> tuple[Path, Path, Path, Path]:
    src_dir = base / "src"
    src_dir.mkdir(parents=True)
    cache_dir = base / "cache"
    cache_dir.mkdir(parents=True)
    helper = src_dir / "helper.agni"
    main = src_dir / "main.agni"
    helper.write_text(
        "module helper;\n\n"
        "pub fn compute(x: i32): i32 {\n"
        "    return x + 1;\n"
        "}\n",
        encoding="utf-8",
    )
    main.write_text(
        "module main;\n"
        "import helper;\n"
        "import std::io;\n\n"
        "struct Pair { a: i32; b: i32; }\n\n"
        "fn main(): i32 {\n"
        "    let p = Pair { a: 1, b: 2 };\n"
        "    let v = helper::compute(p.a + p.b);\n"
        "    if (v == 4) { discard io::println(\"ok\"); }\n"
        "    return 0;\n"
        "}\n",
        encoding="utf-8",
    )
    return src_dir, main, helper, cache_dir


def _write_package_project(
    base: Path,
    with_features: bool = False,
) -> tuple[Path, Path, Path, Path, Path]:
    dep_dir = base / "dep"
    app_dir = base / "app"
    (dep_dir / "src").mkdir(parents=True)
    (app_dir / "src").mkdir(parents=True)
    (dep_dir / "agni.toml").write_text(
        '[package]\nname = "dep"\nversion = "0.1.0"\n',
        encoding="utf-8",
    )
    dep_lib = dep_dir / "src" / "lib.agni"
    dep_lib.write_text(
        "module dep;\n\n"
        "pub fn value(x: i32): i32 {\n"
        "    return x + 1;\n"
        "}\n",
        encoding="utf-8",
    )
    features_toml = ""
    if with_features:
        features_toml = (
            "\n[features]\n"
            'default = ["fast"]\n'
            "fast = []\n"
            'gpu = ["fast"]\n'
        )
    manifest = app_dir / "agni.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n\n'
        '[dependencies]\ndep = { path = "../dep" }\n'
        + features_toml,
        encoding="utf-8",
    )
    main = app_dir / "src" / "main.agni"
    feature_body = ""
    if with_features:
        feature_body = (
            '    @build::feature("fast") { v += 1; }\n'
            '    @build::feature("gpu") { v += 10; }\n'
        )
    main.write_text(
        "module main;\n"
        "import dep;\n\n"
        "fn main(): i32 {\n"
        "    var v: i32 = dep::value(1);\n"
        + feature_body
        + "    return v % 256;\n"
        "}\n",
        encoding="utf-8",
    )
    cache_dir = app_dir / ".agni" / "compiler"
    return app_dir, manifest, main, dep_lib, cache_dir


class DirectFileIncrementalCheckTests(IncrementalCheckTestBase):
    def test_d01_clean_repeat_format_switch_and_bypasses(self) -> None:
        src_dir, main, _, cache_dir = _write_direct_project(self.case_dir)
        base = [str(main), "--cache-root", str(cache_dir)]

        cold_proc, cold_sum, _ = self._run_check(base, src_dir, "cold_text")
        self.assertEqual(cold_proc.returncode, 0, cold_proc.stderr)
        self._assert_miss(cold_sum, "direct cold text")
        self.assertGreater(cold_sum["counters"]["bodies_checked"], 0)
        self.assertTrue(_find_check_manifests(cache_dir), "expected check-manifest under check-cache-1")

        # Clean repeat in plain text hits exactly with 0 bodies/borrow/cgus.
        warm_text, warm_sum, warm_detail = self._run_check(base, src_dir, "warm_text")
        self._assert_warm_hit(warm_text, warm_sum, warm_detail, "direct warm text")

        oracle_text, _, _ = self._run_check(
            base, src_dir, "oracle_text", extra_args=["--no-incremental"]
        )
        self._assert_oracle_parity(warm_text, oracle_text, "direct warm text vs oracle")

        # Switch plain text -> --format json: must match clean oracle byte-for-byte.
        warm_json, warm_json_sum, warm_json_detail = self._run_check(
            base, src_dir, "warm_json", extra_args=["--format", "json"]
        )
        self._assert_warm_hit(warm_json, warm_json_sum, warm_json_detail, "direct warm json")
        oracle_json, _, _ = self._run_check(
            base, src_dir, "oracle_json", extra_args=["--format", "json", "--no-incremental"]
        )
        self._assert_oracle_parity(warm_json, oracle_json, "direct warm json vs oracle")

        # Switch --format json -> plain text again.
        warm_text2, warm_sum2, warm_detail2 = self._run_check(base, src_dir, "warm_text2")
        self._assert_warm_hit(warm_text2, warm_sum2, warm_detail2, "direct warm text again")
        self._assert_oracle_parity(warm_text2, oracle_text, "direct warm text2 vs oracle")

        # Bypass flags: --emit-deps, --emit-layout, --lint must NOT take exact shortcut.
        deps_out = self.case_dir / "deps.d"
        deps_oracle = self.case_dir / "deps_oracle.d"
        p_deps, s_deps, _ = self._run_check(
            base, src_dir, "emit_deps", extra_args=["--emit-deps", str(deps_out)]
        )
        self._assert_miss(s_deps, "direct --emit-deps")
        self.assertGreater(s_deps["counters"]["bodies_checked"], 0)
        self.assertTrue(deps_out.is_file() and deps_out.stat().st_size > 0)
        p_deps_o, _, _ = self._run_check(
            base,
            src_dir,
            "emit_deps_oracle",
            extra_args=["--emit-deps", str(deps_oracle), "--no-incremental"],
        )
        self._assert_oracle_parity(p_deps, p_deps_o, "direct --emit-deps vs oracle")
        self.assertEqual(
            deps_out.read_text(encoding="utf-8"),
            deps_oracle.read_text(encoding="utf-8").replace(str(deps_oracle), str(deps_out)),
        )

        layout_out = self.case_dir / "layout.json"
        layout_oracle = self.case_dir / "layout_oracle.json"
        p_lay, s_lay, _ = self._run_check(
            base, src_dir, "emit_layout", extra_args=["--emit-layout", str(layout_out)]
        )
        self._assert_miss(s_lay, "direct --emit-layout")
        self.assertGreater(s_lay["counters"]["bodies_checked"], 0)
        self.assertTrue(layout_out.is_file() and layout_out.stat().st_size > 0)
        p_lay_o, _, _ = self._run_check(
            base,
            src_dir,
            "emit_layout_oracle",
            extra_args=["--emit-layout", str(layout_oracle), "--no-incremental"],
        )
        self._assert_oracle_parity(p_lay, p_lay_o, "direct --emit-layout vs oracle")
        self.assertEqual(
            layout_out.read_text(encoding="utf-8"), layout_oracle.read_text(encoding="utf-8")
        )

        p_lint, s_lint, _ = self._run_check(base, src_dir, "lint", extra_args=["--lint"])
        self._assert_miss(s_lint, "direct --lint")
        self.assertGreater(s_lint["counters"]["bodies_checked"], 0)
        p_lint_o, _, _ = self._run_check(
            base, src_dir, "lint_oracle", extra_args=["--lint", "--no-incremental"]
        )
        self._assert_oracle_parity(p_lint, p_lint_o, "direct --lint vs oracle")

    def test_d09_invalidation_same_size_mtime_shadow_rename_dep_target(self) -> None:
        src_dir, main, helper, cache_dir = _write_direct_project(self.case_dir)
        base = [str(main), "--cache-root", str(cache_dir)]

        # Prime cache.
        cold_proc, _, _ = self._run_check(base, src_dir, "prime")
        self.assertEqual(cold_proc.returncode, 0, cold_proc.stderr)
        warm_proc, s_hit, d_hit = self._run_check(base, src_dir, "prime_warm")
        self._assert_warm_hit(warm_proc, s_hit, d_hit, "direct prime warm")

        # 1. Same-size edit on entry with restored mtime (valid -> valid).
        _restore_same_size_edit(main, "return 0;", "return 1;")
        p1, s1, _ = self._run_check(base, src_dir, "same_size_valid")
        self._assert_miss(s1, "direct same-size valid edit + restored mtime")
        o1, _, _ = self._run_check(base, src_dir, "same_size_valid_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p1, o1, "direct same-size valid edit")

        # 2. Same-size valid -> invalid edit with restored mtime.
        _restore_same_size_edit(main, "return 1;", "return z;")
        p2, s2, _ = self._run_check(base, src_dir, "same_size_invalid")
        self._assert_miss(s2, "direct same-size invalid edit + restored mtime")
        self.assertNotEqual(p2.returncode, 0)
        o2, _, _ = self._run_check(
            base, src_dir, "same_size_invalid_o", extra_args=["--no-incremental"]
        )
        self._assert_oracle_parity(p2, o2, "direct same-size invalid edit")

        # Restore valid content and re-prime.
        _restore_same_size_edit(main, "return z;", "return 0;")
        p_fix, _, _ = self._run_check(base, src_dir, "restore_main")
        self.assertEqual(p_fix.returncode, 0, p_fix.stderr)

        # 3. Modified imported dependency (same-size + restored mtime).
        _restore_same_size_edit(helper, "return x + 1;", "return x + 2;")
        p_dep, s_dep, _ = self._run_check(base, src_dir, "dep_same_size")
        self._assert_miss(s_dep, "direct modified dep same-size + restored mtime")
        o_dep, _, _ = self._run_check(base, src_dir, "dep_same_size_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p_dep, o_dep, "direct modified dep")

        # 4. Newly added shadow module (`std/io.agni` shadows shipped stdlib -> E0116).
        shadow_dir = src_dir / "std"
        shadow_dir.mkdir()
        shadow_file = shadow_dir / "io.agni"
        shadow_file.write_text("module std::io;\npub fn println(s: string) {}\n", encoding="utf-8")
        p_sh, s_sh, _ = self._run_check(base, src_dir, "shadow_std")
        self._assert_miss(s_sh, "direct shadow std/io.agni")
        self.assertNotEqual(p_sh.returncode, 0)
        self.assertIn("E0116", p_sh.stdout + p_sh.stderr)
        o_sh, _, _ = self._run_check(base, src_dir, "shadow_std_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p_sh, o_sh, "direct shadow module vs oracle")
        shutil.rmtree(shadow_dir)

        # Re-prime after removing shadow.
        p_unsh, _, _ = self._run_check(base, src_dir, "after_shadow")
        self.assertEqual(p_unsh.returncode, 0, p_unsh.stderr)

        # 5. Renamed file (identical bytes).
        renamed = src_dir / "main_renamed.agni"
        renamed.write_bytes(main.read_bytes())
        p_ren, s_ren, _ = self._run_check(
            [str(renamed), "--cache-root", str(cache_dir)], src_dir, "renamed"
        )
        self._assert_miss(s_ren, "direct renamed file")
        o_ren, _, _ = self._run_check(
            [str(renamed), "--cache-root", str(cache_dir)],
            src_dir,
            "renamed_o",
            extra_args=["--no-incremental"],
        )
        self._assert_oracle_parity(p_ren, o_ren, "direct renamed file")

        # 6. Target change.
        p_tgt, s_tgt, _ = self._run_check(
            base, src_dir, "alt_target", extra_args=["--target", ALT_TARGET]
        )
        self._assert_miss(s_tgt, f"direct target change ({ALT_TARGET})")
        o_tgt, _, _ = self._run_check(
            base,
            src_dir,
            "alt_target_o",
            extra_args=["--target", ALT_TARGET, "--no-incremental"],
        )
        self._assert_oracle_parity(p_tgt, o_tgt, "direct alt target")

    def test_d10_warnings_errors_and_repair(self) -> None:
        src_dir, main, _, cache_dir = _write_direct_project(self.case_dir)
        base = [str(main), "--cache-root", str(cache_dir)]
        clean_text = main.read_text(encoding="utf-8")

        # Clean cold -> warm hit.
        p0, _, _ = self._run_check(base, src_dir, "clean_cold")
        self.assertEqual(p0.returncode, 0, p0.stderr)
        pw, sw, dw = self._run_check(base, src_dir, "clean_warm")
        self._assert_warm_hit(pw, sw, dw, "direct clean warm before warning")

        # Warning without --lint (@deprecated -> W0937).
        warn_text = (
            "module main;\n"
            '@deprecated("use newer")\n'
            "fn old_fn(): i32 { return 1; }\n"
            "fn main(): i32 { return old_fn() - 1; }\n"
        )
        main.write_text(warn_text, encoding="utf-8")
        p_warn, s_warn, _ = self._run_check(
            base, src_dir, "warn_json", extra_args=["--format", "json"]
        )
        self._assert_miss(s_warn, "direct warning must not false-hit")
        self.assertEqual(p_warn.returncode, 0, p_warn.stdout + p_warn.stderr)
        warn_data = json.loads(p_warn.stdout)
        self.assertTrue(
            any(d.get("code") == "W0937" for d in warn_data.get("diagnostics", [])),
            f"W0937 suppressed: {warn_data}",
        )
        o_warn, _, _ = self._run_check(
            base, src_dir, "warn_json_o", extra_args=["--format", "json", "--no-incremental"]
        )
        self._assert_oracle_parity(p_warn, o_warn, "direct warning json vs oracle")

        # --deny-warnings must fail.
        p_deny, s_deny, _ = self._run_check(
            base, src_dir, "deny_warn", extra_args=["--deny-warnings", "--format", "json"]
        )
        self._assert_miss(s_deny, "direct --deny-warnings")
        self.assertNotEqual(p_deny.returncode, 0)
        o_deny, _, _ = self._run_check(
            base,
            src_dir,
            "deny_warn_o",
            extra_args=["--deny-warnings", "--format", "json", "--no-incremental"],
        )
        self._assert_oracle_parity(p_deny, o_deny, "direct --deny-warnings vs oracle")

        # Syntax/type error must fail and MUST NOT cache failure.
        main.write_text("module main;\nfn main(): i32 { return nope; }\n", encoding="utf-8")
        p_err1, s_err1, _ = self._run_check(base, src_dir, "err1")
        self._assert_miss(s_err1, "direct error 1")
        self.assertNotEqual(p_err1.returncode, 0)
        p_err2, s_err2, _ = self._run_check(base, src_dir, "err2")
        self._assert_miss(s_err2, "direct error 2 must not cache failure")
        self.assertNotEqual(p_err2.returncode, 0)
        o_err, _, _ = self._run_check(base, src_dir, "err_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p_err2, o_err, "direct error vs oracle")

        # Repair back to clean -> cold/valid -> repeat hits again.
        main.write_text(clean_text, encoding="utf-8")
        p_rep, _, _ = self._run_check(base, src_dir, "repair")
        self.assertEqual(p_rep.returncode, 0, p_rep.stderr)
        p_rep_w, s_rep_w, d_rep_w = self._run_check(base, src_dir, "repair_warm")
        self._assert_warm_hit(p_rep_w, s_rep_w, d_rep_w, "direct repeat after repair")

    def test_d11_d12_corruption_and_build_isolation(self) -> None:
        src_dir, main, _, cache_dir = _write_direct_project(self.case_dir)
        base = [str(main), "--cache-root", str(cache_dir)]

        # Prime check manifest.
        p0, _, _ = self._run_check(base, src_dir, "prime")
        self.assertEqual(p0.returncode, 0, p0.stderr)
        manifests = _find_check_manifests(cache_dir)
        self.assertTrue(manifests, f"expected check-manifest under {cache_dir}/check-cache-1")

        # Truncate check-manifest -> safe miss and recovery.
        for mf in manifests:
            raw = mf.read_bytes()
            mf.write_bytes(raw[: max(1, len(raw) // 2)])
        pt, st, _ = self._run_check(base, src_dir, "after_truncate")
        self.assertEqual(pt.returncode, 0, pt.stderr)
        self._assert_miss(st, "direct truncated check-manifest")
        pt_w, st_w, dt_w = self._run_check(base, src_dir, "recover_after_truncate")
        self._assert_warm_hit(pt_w, st_w, dt_w, "direct recovery after truncate")

        # Flip a bit in check-manifest -> safe miss and recovery.
        manifests = _find_check_manifests(cache_dir)
        self.assertTrue(manifests)
        for mf in manifests:
            data = bytearray(mf.read_bytes())
            data[len(data) // 2] ^= 0x01
            mf.write_bytes(bytes(data))
        pf, sf, _ = self._run_check(base, src_dir, "after_bitflip")
        self.assertEqual(pf.returncode, 0, pf.stderr)
        self._assert_miss(sf, "direct bit-flipped check-manifest")
        pf_w, sf_w, df_w = self._run_check(base, src_dir, "recover_after_bitflip")
        self._assert_warm_hit(pf_w, sf_w, df_w, "direct recovery after bitflip")

        # Isolation: `agni check` followed by `agni build`.
        exe_out = self.case_dir / f"app{EXE_EXT}"
        build_t = self._next_timings("build_after_check")
        pb = self._run_cmd(
            [
                "build",
                str(main),
                "--cache-root",
                str(cache_dir),
                "-o",
                str(exe_out),
                "--timings",
                str(build_t),
                "--no-daemon",
            ],
            cwd=src_dir,
        )
        self.assertEqual(pb.returncode, 0, pb.stdout + pb.stderr)
        bs, _ = _read_timings(build_t)
        self.assertFalse(bs.get("cache_hit"), "build must not hit check-manifest")
        self.assertTrue(exe_out.is_file(), "build must produce executable after check")
        run_exe = subprocess.run([str(exe_out)], capture_output=True, text=True, check=False)
        self.assertEqual(run_exe.returncode, 0, run_exe.stdout + run_exe.stderr)
        self.assertIn("ok", run_exe.stdout)

        # Isolation: `agni build` followed by `agni check` on a fresh cache root.
        cache_dir2 = self.case_dir / "cache2"
        exe_out2 = self.case_dir / f"app2{EXE_EXT}"
        pb2 = self._run_cmd(
            [
                "build",
                str(main),
                "--cache-root",
                str(cache_dir2),
                "-o",
                str(exe_out2),
                "--no-daemon",
            ],
            cwd=src_dir,
        )
        self.assertEqual(pb2.returncode, 0, pb2.stdout + pb2.stderr)
        self.assertTrue(exe_out2.is_file())
        base2 = [str(main), "--cache-root", str(cache_dir2)]
        pc1, sc1, _ = self._run_check(base2, src_dir, "check_after_build_cold")
        self.assertEqual(pc1.returncode, 0, pc1.stderr)
        self._assert_miss(sc1, "first check after build must not fake check-manifest hit")
        pc2, sc2, dc2 = self._run_check(base2, src_dir, "check_after_build_warm")
        self._assert_warm_hit(pc2, sc2, dc2, "second check after build must hit check-manifest")

    def test_mode_switches_off_observe_verify_use(self) -> None:
        src_dir, main, _, cache_dir = _write_direct_project(self.case_dir)
        base = [str(main), "--cache-root", str(cache_dir)]

        # Prime with default/use mode.
        p0, _, _ = self._run_check(base, src_dir, "prime", check_mode="use")
        self.assertEqual(p0.returncode, 0, p0.stderr)

        # off: must run full check and NOT hit.
        p_off, s_off, _ = self._run_check(base, src_dir, "mode_off", check_mode="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        self._assert_miss(s_off, "mode=off")
        self.assertGreater(s_off["counters"]["bodies_checked"], 0)

        # observe: runs full check while recording hit observation in 0.2-detail.
        p_obs, s_obs, d_obs = self._run_check(base, src_dir, "mode_observe", check_mode="observe")
        self.assertEqual(p_obs.returncode, 0, p_obs.stderr)
        self.assertGreater(s_obs["counters"]["bodies_checked"], 0)
        self.assertGreaterEqual(_check_exact_hits(d_obs), 1, f"mode=observe: {d_obs.get('check_cache')}")

        # verify: runs full check and verifies parity (exit 0).
        p_ver, s_ver, _ = self._run_check(base, src_dir, "mode_verify", check_mode="verify")
        self.assertEqual(p_ver.returncode, 0, p_ver.stderr)
        self.assertGreater(s_ver["counters"]["bodies_checked"], 0)

        # use: hits with 0 bodies_checked and 0 borrow_runs.
        p_use, s_use, d_use = self._run_check(base, src_dir, "mode_use", check_mode="use")
        self._assert_warm_hit(p_use, s_use, d_use, "mode=use")


class PackageIncrementalCheckTests(IncrementalCheckTestBase):
    def _fetch_package(self, manifest: Path, app_dir: Path) -> None:
        proc = self._run_cmd(["fetch", "--manifest-path", str(manifest), "--offline"], cwd=app_dir)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_d01_package_clean_repeat_format_switch_and_lint(self) -> None:
        app_dir, manifest, _, _, cache_dir = _write_package_project(self.case_dir)
        self._fetch_package(manifest, app_dir)
        base = ["--manifest-path", str(manifest), "--offline"]

        cold_p, cold_s, _ = self._run_check(base, app_dir, "pkg_cold")
        self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
        self._assert_miss(cold_s, "package cold text")
        self.assertTrue(_find_check_manifests(cache_dir), f"expected check-manifest under {cache_dir}")

        warm_p, warm_s, warm_d = self._run_check(base, app_dir, "pkg_warm")
        self._assert_warm_hit(warm_p, warm_s, warm_d, "package warm text")
        oracle_p, _, _ = self._run_check(
            base, app_dir, "pkg_oracle_text", extra_args=["--no-incremental"]
        )
        self._assert_oracle_parity(warm_p, oracle_p, "package warm text vs oracle")

        warm_j, warm_js, warm_jd = self._run_check(
            base, app_dir, "pkg_warm_json", extra_args=["--json"]
        )
        self._assert_warm_hit(warm_j, warm_js, warm_jd, "package warm --json")
        oracle_j, _, _ = self._run_check(
            base, app_dir, "pkg_oracle_json", extra_args=["--json", "--no-incremental"]
        )
        self._assert_oracle_parity(warm_j, oracle_j, "package warm --json vs oracle")

        warm_t2, warm_t2s, warm_t2d = self._run_check(base, app_dir, "pkg_warm_text_again")
        self._assert_warm_hit(warm_t2, warm_t2s, warm_t2d, "package warm text again")
        self._assert_oracle_parity(warm_t2, oracle_p, "package warm text2 vs oracle")

        # --lint bypasses exact shortcut.
        lint_p, lint_s, _ = self._run_check(base, app_dir, "pkg_lint", extra_args=["--lint"])
        self._assert_miss(lint_s, "package --lint")
        self.assertGreater(lint_s["counters"]["bodies_checked"], 0)
        lint_o, _, _ = self._run_check(
            base, app_dir, "pkg_lint_o", extra_args=["--lint", "--no-incremental"]
        )
        self._assert_oracle_parity(lint_p, lint_o, "package --lint vs oracle")

    def test_d09_package_invalidation_dep_shadow_and_features(self) -> None:
        app_dir, manifest, main, dep_lib, _ = _write_package_project(
            self.case_dir, with_features=True
        )
        self._fetch_package(manifest, app_dir)
        base = ["--manifest-path", str(manifest), "--offline"]

        p0, _, _ = self._run_check(base, app_dir, "pkg_prime")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        pw, sw, dw = self._run_check(base, app_dir, "pkg_prime_warm")
        self._assert_warm_hit(pw, sw, dw, "package prime warm")

        # 1. Same-size edit to entry with restored mtime.
        _restore_same_size_edit(main, "dep::value(1)", "dep::value(2)")
        p1, s1, _ = self._run_check(base, app_dir, "pkg_main_same_size")
        self._assert_miss(s1, "package same-size entry edit + restored mtime")
        o1, _, _ = self._run_check(base, app_dir, "pkg_main_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p1, o1, "package same-size entry edit")

        # 2. Same-size edit to imported path dependency with restored mtime.
        _restore_same_size_edit(dep_lib, "return x + 1;", "return x + 2;")
        p2, s2, _ = self._run_check(base, app_dir, "pkg_dep_same_size")
        self._assert_miss(s2, "package same-size dep edit + restored mtime")
        o2, _, _ = self._run_check(base, app_dir, "pkg_dep_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(p2, o2, "package same-size dep edit")

        # 3. Feature change invalidates check cache.
        pf, sf, _ = self._run_check(
            base, app_dir, "pkg_feat_gpu", extra_args=["--features", "gpu"]
        )
        self._assert_miss(sf, "package feature change (--features gpu)")
        of, _, _ = self._run_check(
            base,
            app_dir,
            "pkg_feat_gpu_o",
            extra_args=["--features", "gpu", "--no-incremental"],
        )
        self._assert_oracle_parity(pf, of, "package --features gpu vs oracle")

        pnd, snd, _ = self._run_check(
            base, app_dir, "pkg_no_default_feat", extra_args=["--no-default-features"]
        )
        self._assert_miss(snd, "package --no-default-features")
        ond, _, _ = self._run_check(
            base,
            app_dir,
            "pkg_no_default_feat_o",
            extra_args=["--no-default-features", "--no-incremental"],
        )
        self._assert_oracle_parity(pnd, ond, "package --no-default-features vs oracle")

        # 4. Local shadow module matching dependency alias -> E0113.
        shadow_dep = app_dir / "src" / "dep.agni"
        shadow_dep.write_text("module dep;\npub fn value(x: i32): i32 { return x; }\n", encoding="utf-8")
        psh, ssh, _ = self._run_check(base, app_dir, "pkg_shadow_dep")
        self._assert_miss(ssh, "package shadow dep.agni")
        self.assertNotEqual(psh.returncode, 0)
        self.assertIn("E0113", psh.stdout + psh.stderr)
        osh, _, _ = self._run_check(base, app_dir, "pkg_shadow_o", extra_args=["--no-incremental"])
        self._assert_oracle_parity(psh, osh, "package shadow module vs oracle")

    def test_d10_package_warnings_errors_and_repair(self) -> None:
        app_dir, manifest, main, _, _ = _write_package_project(self.case_dir)
        self._fetch_package(manifest, app_dir)
        base = ["--manifest-path", str(manifest), "--offline"]
        clean_text = main.read_text(encoding="utf-8")

        p0, _, _ = self._run_check(base, app_dir, "pkg_clean")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)

        main.write_text(
            "module main;\n"
            '@deprecated("use v2")\n'
            "fn old_fn(): i32 { return 1; }\n"
            "fn main(): i32 { return old_fn() - 1; }\n",
            encoding="utf-8",
        )
        pw, sw, _ = self._run_check(base, app_dir, "pkg_warn", extra_args=["--format", "json"])
        self._assert_miss(sw, "package warning")
        self.assertEqual(pw.returncode, 0, pw.stdout + pw.stderr)
        self.assertIn("W0937", pw.stdout)
        pd, sd, _ = self._run_check(
            base, app_dir, "pkg_deny", extra_args=["--deny-warnings", "--format", "json"]
        )
        self._assert_miss(sd, "package --deny-warnings")
        self.assertNotEqual(pd.returncode, 0)

        main.write_text("module main;\nfn main(): i32 { return missing_sym; }\n", encoding="utf-8")
        pe, se, _ = self._run_check(base, app_dir, "pkg_err")
        self._assert_miss(se, "package error")
        self.assertNotEqual(pe.returncode, 0)

        main.write_text(clean_text, encoding="utf-8")
        pr, _, _ = self._run_check(base, app_dir, "pkg_repair")
        self.assertEqual(pr.returncode, 0, pr.stdout + pr.stderr)
        prw, srw, drw = self._run_check(base, app_dir, "pkg_repair_warm")
        self._assert_warm_hit(prw, srw, drw, "package repeat after repair")

    def test_d11_d12_package_corruption_isolation_and_modes(self) -> None:
        app_dir, manifest, _, _, cache_dir = _write_package_project(self.case_dir)
        self._fetch_package(manifest, app_dir)
        base = ["--manifest-path", str(manifest), "--offline"]

        p0, _, _ = self._run_check(base, app_dir, "pkg_prime")
        self.assertEqual(p0.returncode, 0, p0.stdout + p0.stderr)
        manifests = _find_check_manifests(cache_dir)
        self.assertTrue(manifests, f"expected check-manifest under {cache_dir}")

        # Truncate recovery.
        for mf in manifests:
            raw = mf.read_bytes()
            mf.write_bytes(raw[: max(1, len(raw) // 2)])
        pt, st, _ = self._run_check(base, app_dir, "pkg_truncate")
        self.assertEqual(pt.returncode, 0, pt.stdout + pt.stderr)
        self._assert_miss(st, "package truncated check-manifest")
        ptw, stw, dtw = self._run_check(base, app_dir, "pkg_truncate_recover")
        self._assert_warm_hit(ptw, stw, dtw, "package recovery after truncate")

        # Bitflip recovery.
        manifests = _find_check_manifests(cache_dir)
        self.assertTrue(manifests)
        for mf in manifests:
            buf = bytearray(mf.read_bytes())
            buf[len(buf) // 2] ^= 0x02
            mf.write_bytes(bytes(buf))
        pf, sf, _ = self._run_check(base, app_dir, "pkg_bitflip")
        self.assertEqual(pf.returncode, 0, pf.stdout + pf.stderr)
        self._assert_miss(sf, "package bit-flipped check-manifest")
        pfw, sfw, dfw = self._run_check(base, app_dir, "pkg_bitflip_recover")
        self._assert_warm_hit(pfw, sfw, dfw, "package recovery after bitflip")

        # Package check -> build isolation: executable must be created and run cleanly.
        build_t = self._next_timings("pkg_build_after_check")
        pb = self._run_cmd(
            [
                "build",
                "--manifest-path",
                str(manifest),
                "--offline",
                "--no-daemon",
                "--debug=none",
                "--timings",
                str(build_t),
            ],
            cwd=app_dir,
        )
        self.assertEqual(pb.returncode, 0, pb.stdout + pb.stderr)
        bs, _ = _read_timings(build_t)
        self.assertFalse(bs.get("cache_hit"), "package build must not hit check-manifest")
        exe_path = app_dir / ".agni" / "build" / "dev" / f"app{EXE_EXT}"
        self.assertTrue(exe_path.is_file(), f"missing package executable {exe_path}")
        run_res = subprocess.run([str(exe_path)], capture_output=True, text=True, check=False)
        self.assertEqual(run_res.returncode, 2, f"expected exit 2 from dep::value(1): {run_res}")

        # Package build -> check isolation on a fresh project.
        fresh_dir = self.case_dir / "pkg_build_first"
        app2, manifest2, _, _, _ = _write_package_project(fresh_dir)
        base2 = ["--manifest-path", str(manifest2), "--offline"]
        pb2 = self._run_cmd(["build", *base2, "--no-daemon"], cwd=app2)
        self.assertEqual(pb2.returncode, 0, pb2.stdout + pb2.stderr)
        pc1, sc1, _ = self._run_check(base2, app2, "pkg_check_after_build_cold")
        self.assertEqual(pc1.returncode, 0, pc1.stdout + pc1.stderr)
        self._assert_miss(sc1, "package first check after build must not fake hit")
        pc2, sc2, dc2 = self._run_check(base2, app2, "pkg_check_after_build_warm")
        self._assert_warm_hit(pc2, sc2, dc2, "package second check after build must hit")

        # Package mode switches.
        p_off, s_off, _ = self._run_check(base, app_dir, "pkg_mode_off", check_mode="off")
        self.assertEqual(p_off.returncode, 0, p_off.stdout + p_off.stderr)
        self._assert_miss(s_off, "package mode=off")
        self.assertGreater(s_off["counters"]["bodies_checked"], 0)

        p_obs, s_obs, d_obs = self._run_check(base, app_dir, "pkg_mode_observe", check_mode="observe")
        self.assertEqual(p_obs.returncode, 0, p_obs.stdout + p_obs.stderr)
        self.assertGreater(s_obs["counters"]["bodies_checked"], 0)
        self.assertGreaterEqual(
            _check_exact_hits(d_obs), 1, f"package mode=observe: {d_obs.get('check_cache')}"
        )

        p_ver, s_ver, _ = self._run_check(base, app_dir, "pkg_mode_verify", check_mode="verify")
        self.assertEqual(p_ver.returncode, 0, p_ver.stdout + p_ver.stderr)
        self.assertGreater(s_ver["counters"]["bodies_checked"], 0)

        p_use, s_use, d_use = self._run_check(base, app_dir, "pkg_mode_use", check_mode="use")
        self._assert_warm_hit(p_use, s_use, d_use, "package mode=use")


def main() -> int:
    _resolve_config()
    loader = unittest.defaultTestLoader
    suite = unittest.TestSuite(
        [
            loader.loadTestsFromTestCase(DirectFileIncrementalCheckTests),
            loader.loadTestsFromTestCase(PackageIncrementalCheckTests),
        ]
    )
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    finally:
        if _TEMP_DIR is not None:
            _TEMP_DIR.cleanup()
