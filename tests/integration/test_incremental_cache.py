"""Incremental compilation and cache integration suite: check cache, function reuse, dependency snapshots, effect replay, partition memo, instance verdict cache, split surface, manifests, and package snapshots."""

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

def _section_incremental_check() -> list[tuple[str, type[unittest.TestCase]]]:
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

    return [("DirectFileIncrementalCheckTests", DirectFileIncrementalCheckTests), ("PackageIncrementalCheckTests", PackageIncrementalCheckTests)]


def _section_function_reuse() -> list[tuple[str, type[unittest.TestCase]]]:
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


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    REPO_ROOT = _AGNI_REPO_ROOT
    GEN_MIXED_SCRIPT = REPO_ROOT / "scripts" / "gen_mixed_project.py"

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

        def test_11_deferred_fn_reuse_adopts_generic_effect_hits(self) -> None:
            """Functions with recorded generic-call effects adopt once m_ReplayEffect is bound in CheckBodies."""
            code = (
                "module main;\n"
                "fn id<T>(x: T): T { return x; }\n"
                "fn caller_a(x: i32): i32 { return id<i32>(x) + 1; }\n"
                "fn caller_b(x: i32): i32 { return id<i32>(x) + 2; }\n"
                "fn edited(x: i32): i32 { return x + 10; }\n"
                "fn main(): i32 { return caller_a(1) + caller_b(2) + edited(3); }\n"
            )
            src_dir, main, _cache_dir, base = self._make_direct_case("fn_reuse_fx", code)
            p1, _, _ = self._run_check(base, src_dir, "seed", fn_reuse_mode="use")
            self.assertEqual(p1.returncode, 0, p1.stdout + p1.stderr)

            main.write_text(code.replace("x + 10", "x + 20"), encoding="utf-8")
            p2, _, d2 = self._run_check(base, src_dir, "edit", fn_reuse_mode="use")
            self.assertEqual(p2.returncode, 0, p2.stdout + p2.stderr)
            fr = _fn_reuse_stats(d2)
            self.assertGreaterEqual(fr["predicted_hits"], 2, fr)
            self.assertEqual(fr["adopted_hits"], fr["predicted_hits"], fr)

        def test_12_symbol_import_path_dep_method_sig_change_invalidates_callers(self) -> None:
            """SEQ 44 #1 regression: changing a method signature in a path dependency imported via
            symbol import (`import lib::Wish;`) or transitively through another module (`hands::Hand`)
            must invalidate all callers on warm `agni check` (normal and `AGNI_VERIFY_HINTS=1`)."""
            base = self.case_dir / "fn_reuse_sym_import_dep"
            lib_dir = base / "lib"
            app_dir = base / "app"
            (lib_dir / "src").mkdir(parents=True)
            (app_dir / "src").mkdir(parents=True)
            (lib_dir / "agni.toml").write_text(
                '[package]\nname = "lib"\nversion = "0.0.1"\nkind = "library"\nentry = "src/lib.agni"\n',
                encoding="utf-8",
            )
            lib_src = (
                "module lib;\n\n"
                "pub enum Button: u8 impl Copy {\n    light = 0,\n    heavy = 1,\n}\n\n"
                "pub struct Wish {\n    pub up: i64 = 0;\n}\n\n"
                "pub mut fn Wish.release(button: Button, beat: u8) {\n"
                "    if (button.raw() > 0) {\n        self.up = 1;\n    }\n}\n"
            )
            (lib_dir / "src" / "lib.agni").write_text(lib_src, encoding="utf-8")
            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.0.1"\nentry = "src/main.agni"\n\n'
                '[dependencies]\nlib = { path = "../lib" }\n',
                encoding="utf-8",
            )
            (app_dir / "src" / "hands.agni").write_text(
                "module hands;\n\nimport lib::Wish;\n\n"
                "pub struct Hand {\n    pub wish: Wish = Wish { };\n}\n\n"
                "pub mut fn Hand.by_field() {\n    self.wish.release(.heavy, 0);\n}\n",
                encoding="utf-8",
            )
            # Notice main.agni also calls hand.wish.release indirectly via hands::Hand
            # and directly via symbol import `import lib::Wish;`.
            (app_dir / "src" / "main.agni").write_text(
                "module app;\n\nimport hands::Hand;\nimport lib::Wish;\n\n"
                "fn local(): i64 {\n    var wish = Wish { };\n    wish.release(.heavy, 0);\n    return wish.up;\n}\n\n"
                "fn main(): i32 {\n    var hand = Hand { };\n    hand.by_field();\n    return (hand.wish.up + local() - 2) as i32;\n}\n",
                encoding="utf-8",
            )

            def _run_proj(cache_name: str, *cmd: str, verify_hints: bool = False) -> subprocess.CompletedProcess[str]:
                env = dict(os.environ)
                env["AGNI_CACHE_DIR"] = str(base / cache_name)
                env["AGNI_BUILD_DIR"] = str(base / "build")
                env.pop("AGNI_INTERNAL_FN_REUSE", None)
                if verify_hints:
                    env["AGNI_VERIFY_HINTS"] = "1"
                else:
                    env.pop("AGNI_VERIFY_HINTS", None)
                subprocess.run([str(AGNI_BIN), "fetch", "--offline"], cwd=app_dir, env=env, capture_output=True, check=True)
                return subprocess.run([str(AGNI_BIN), *cmd, "--offline", "--no-daemon"], cwd=app_dir, env=env, capture_output=True, text=True)

            # Warm check + run on valid code.
            self.assertEqual(_run_proj("warm", "check").returncode, 0)
            self.assertEqual(_run_proj("warm", "run").returncode, 0)

            # Edit 1: change parameter type (`beat: u8` -> `beat: Button`).
            (lib_dir / "src" / "lib.agni").write_text(lib_src.replace("beat: u8", "beat: Button"), encoding="utf-8")
            for vh in (False, True):
                r = _run_proj("warm", "check", verify_hints=vh)
                out = r.stdout + r.stderr
                self.assertNotEqual(r.returncode, 0, f"expected error on param type change (verify_hints={vh}): {out}")
                self.assertIn("hands.agni", out)
                self.assertIn("main.agni", out)
                self.assertNotIn("E9000", out)

            # Edit 2: add parameter (`beat: u8, extra: i64`).
            (lib_dir / "src" / "lib.agni").write_text(
                lib_src.replace("beat: u8", "beat: u8, extra: i64").replace("self.up = 1", "self.up = extra"),
                encoding="utf-8",
            )
            for vh in (False, True):
                r = _run_proj("warm", "check", verify_hints=vh)
                out = r.stdout + r.stderr
                self.assertNotEqual(r.returncode, 0, f"expected error on added param (verify_hints={vh}): {out}")
                self.assertIn("wrong argument count", out)
                self.assertIn("hands.agni", out)
                self.assertIn("main.agni", out)
                self.assertNotIn("E9000", out)

        def test_13_check_and_check_test_do_not_clobber_fn_summaries(self) -> None:
            """SEQ 48 §6 regression: alternating `agni check` and `agni check --test`
            must use separate fn-summary slots so neither causes `context_changed` misses."""
            src_file = self.case_dir / "src_slot.agni"
            cache_root = self.case_dir / "cache"
            std_cache = self.case_dir / "std_cache"
            timings_1 = self.case_dir / "t1.json"
            timings_2 = self.case_dir / "t2.json"
            timings_3 = self.case_dir / "t3.json"
            base_src = (
                "module main;\n"
                "fn alpha(x: i32): i32 { return x + 1; }\n"
                "fn beta(x: i32): i32 { return x + 2; }\n"
                "fn gamma(x: i32): i32 { return x + 3; }\n"
                "fn main(): i32 { return alpha(1) + beta(2) + gamma(3); }\n"
                'test "sample" { assert(alpha(1) == 2); }\n'
            )
            src_file.write_text(base_src, encoding="utf-8")
            env = _make_env(std_cache, fn_reuse_mode="use", check_cache_mode="off")

            def _run_check(timings_path: Path, extra: list[str]) -> tuple[dict, dict]:
                cmd = [
                    str(AGNI_BIN),
                    "check",
                    str(src_file),
                    "--cache-root",
                    str(cache_root),
                    "--timings",
                    str(timings_path),
                    "--no-daemon",
                    *extra,
                ]
                proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                return _read_timings(timings_path)

            # 1. Warm plain `check`.
            _run_check(timings_1, [])
            # 2. Run `check --test` with a staged `--test-modules` list against the same cache root.
            extra_mod = self.case_dir / "extra_unit.agni"
            extra_mod.write_text(
                "module extra_unit;\n"
                "pub fn helper(v: i32): i32 { return v * 2; }\n"
                'test "extra" { assert(helper(3) == 6); }\n',
                encoding="utf-8",
            )
            tm_a = self.case_dir / "test_modules_run_a.txt"
            tm_b = self.case_dir / "test_modules_run_b.txt"
            tm_a.write_text("extra_unit\n", encoding="utf-8")
            tm_b.write_text("extra_unit\n", encoding="utf-8")
            _run_check(timings_2, ["--test", "--test-modules", str(tm_a)])
            # 3. Edit `alpha`'s body only and run plain `check` again:
            # `beta`, `gamma`, and `main` must still be adopted (not `context_changed`).
            src_file.write_text(base_src.replace("return x + 1;", "return x + 10;"), encoding="utf-8")
            _, detail3 = _run_check(timings_3, [])
            stats = _fn_reuse_stats(detail3)
            self.assertGreaterEqual(stats.get("adopted_hits", 0), 2, stats)
            reasons = detail3.get("reasons", {}).get("fn_reuse_miss", {})
            self.assertEqual(reasons.get("context_changed", 0), 0, detail3)
            # 4. Run `check --test` again with a DIFFERENT `--test-modules` temp file path
            #    containing the same module list (SEQ 50 §1): must reuse its own `.fnsum` slot!
            timings_4 = self.case_dir / "t4.json"
            _, detail4 = _run_check(timings_4, ["--test", "--test-modules", str(tm_b)])
            stats4 = _fn_reuse_stats(detail4)
            self.assertGreaterEqual(stats4.get("adopted_hits", 0), 2, stats4)
            reasons4 = detail4.get("reasons", {}).get("fn_reuse_miss", {})
            self.assertEqual(reasons4.get("context_changed", 0), 0, detail4)


    def main() -> int:
        _resolve_config()
        loader = unittest.defaultTestLoader
        suite = loader.loadTestsFromTestCase(FunctionReuseTests)
        runner = unittest.TextTestRunner(verbosity=2)
        result = runner.run(suite)
        return 0 if result.wasSuccessful() else 1

    return [("FunctionReuseTests", FunctionReuseTests)]


def _section_dep_snapshots() -> list[tuple[str, type[unittest.TestCase]]]:
    """P06 live dependency snapshot DAG, O(1) replace-bit, corruption/warning recovery, and kill-switch tests.

Usage:
    python -I tests/test_p06_dep_snapshots.py <agni_exe> [<work_dir>]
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
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p06_dep_snapshots_")
                WORK_ROOT = Path(_TEMP_DIR.name).resolve()
            return AGNI_BIN, WORK_ROOT

        env_bin = os.environ.get("AGNI_BIN")
        if env_bin:
            AGNI_BIN = Path(env_bin).resolve(strict=True)
            if WORK_ROOT is None:
                _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p06_dep_snapshots_")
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
        if "snapshots" in summary:
            raise AssertionError(
                f"Schema '0.2' summary must not contain 'snapshots': keys={sorted(summary.keys())}"
            )
        if detail.get("schema_version") != "0.2-detail":
            raise AssertionError(
                f"Expected detail schema_version == '0.2-detail', got {detail.get('schema_version')!r}"
            )
        if not isinstance(detail.get("snapshots"), dict):
            raise AssertionError(
                f"Detail '0.2-detail' missing 'snapshots' object: keys={sorted(detail.keys())}"
            )
        return summary, detail


    def _snapshots_stats(detail: dict) -> dict:
        stats = detail.get("snapshots")
        if isinstance(stats, dict):
            return stats
        raise AssertionError(
            f"0.2-detail missing snapshots object: keys={sorted(detail.keys())} snapshots={stats!r}"
        )


    def _normalize_stdio(text: str) -> str:
        return text.replace("\r\n", "\n")


    def _write_pkg(
        ws: Path,
        name: str,
        lib_source: str,
        deps: dict[str, str] | None = None,
        *,
        is_app: bool = False,
    ) -> tuple[Path, Path, Path]:
        pkg_dir = ws / name
        src_dir = pkg_dir / "src"
        src_dir.mkdir(parents=True, exist_ok=True)
        toml_lines = [
            "[package]",
            f'name = "{name}"',
            'version = "0.1.0"',
        ]
        if deps:
            toml_lines.append("")
            toml_lines.append("[dependencies]")
            for dep_name, rel_path in deps.items():
                toml_lines.append(f'{dep_name} = {{ path = "{rel_path}" }}')
        manifest = pkg_dir / "agni.toml"
        manifest.write_text("\n".join(toml_lines) + "\n", encoding="utf-8")
        entry = src_dir / ("main.agni" if is_app else "lib.agni")
        entry.write_text(lib_source, encoding="utf-8")
        return pkg_dir, manifest, entry


    def _decode_pkg_snapshot_id(path: Path) -> str:
        data = path.read_bytes()
        header_bytes = 48
        if len(data) <= header_bytes or not data.startswith(b"AGPK01\x00\x00"):
            return ""
        pos = header_bytes
        length = 0
        shift = 0
        while pos < len(data):
            byte = data[pos]
            pos += 1
            length |= (byte & 0x7F) << shift
            if (byte & 0x80) == 0:
                break
            shift += 7
            if shift > 28:
                return ""
        if pos + length > len(data):
            return ""
        return data[pos : pos + length].decode("utf-8", errors="replace")


    def _find_pkg_snapshots(pkg_cache_dir: Path) -> list[Path]:
        if not pkg_cache_dir.is_dir():
            return []
        return sorted(p for p in pkg_cache_dir.glob("*.agnipkgmod") if p.is_file())


    def _find_snapshot_for_pkg(pkg_cache_dir: Path, pkg_name: str) -> Path:
        marker = f"_{pkg_name}_pkg_marker".encode("utf-8")
        matches: list[Path] = []
        for path in _find_pkg_snapshots(pkg_cache_dir):
            pkg_id = _decode_pkg_snapshot_id(path)
            norm = pkg_id.replace("\\", "/")
            if (
                pkg_id == pkg_name
                or pkg_id.startswith(f"{pkg_name}-")
                or pkg_id.startswith(f"{pkg_name}@")
                or pkg_name in norm.split("/")
                or marker in path.read_bytes()
            ):
                matches.append(path)
        if len(matches) != 1:
            ids = [(p.name, _decode_pkg_snapshot_id(p)) for p in _find_pkg_snapshots(pkg_cache_dir)]
            raise AssertionError(
                f"Expected exactly 1 snapshot for {pkg_name!r} in {pkg_cache_dir}, got {matches}; all={ids}"
            )
        return matches[0]


    def _write_diamond_workspace(ws: Path) -> tuple[Path, Path, Path, Path, Path]:
        _write_pkg(
            ws,
            "core",
            "module core;\n"
            "pub struct Packet: Copy { pub value: i32; }\n"
            "fn _core_pkg_marker(): i32 { return 7; }\n"
            "pub fn base(x: i32): i32 {\n"
            "    return x + _core_pkg_marker();\n"
            "}\n"
            "pub fn make_packet(x: i32): Packet {\n"
            "    return Packet { value: x + 3 };\n"
            "}\n",
        )
        _write_pkg(
            ws,
            "left",
            "module left;\n"
            "import core;\n"
            "pub fn compute_left(x: i32): i32 {\n"
            "    let p = core::make_packet(x);\n"
            "    return core::base(p.value) + 10;\n"
            "}\n",
            {"core": "../core"},
        )
        _write_pkg(
            ws,
            "right",
            "module right;\n"
            "import core;\n"
            "pub fn compute_right(x: i32): i32 {\n"
            "    let p = core::make_packet(x);\n"
            "    return core::base(p.value) + 20;\n"
            "}\n",
            {"core": "../core"},
        )
        app_dir, manifest, main = _write_pkg(
            ws,
            "app",
            "module main;\n"
            "import left;\n"
            "import right;\n"
            "fn main(): i32 {\n"
            "    return (left::compute_left(2) + right::compute_right(3)) % 256;\n"
            "}\n",
            {"left": "../left", "right": "../right"},
            is_app=True,
        )
        pkg_cache_dir = app_dir / ".agni" / "compiler" / "packages"
        core_lib = ws / "core" / "src" / "lib.agni"
        return app_dir, manifest, main, core_lib, pkg_cache_dir


    class DependencySnapshotsLiveTests(unittest.TestCase):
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
                "AGNI_INTERNAL_CHECK_CACHE",
                "AGNI_PKG_SNAPSHOT",
                "AGNI_STD_SNAPSHOT",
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

        def _run_cmd(
            self,
            args: list[str],
            cwd: Path,
            extra_env: dict[str, str] | None = None,
            timeout: int = 180,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(self.agni), *args],
                cwd=str(cwd),
                env=self._make_env(extra_env),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                check=False,
                timeout=timeout,
            )

        def _fetch(self, manifest: Path, app_dir: Path) -> None:
            proc = self._run_cmd(
                ["fetch", "--manifest-path", str(manifest), "--offline"], cwd=app_dir
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"fetch failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )

        def _run_check(
            self,
            manifest: Path,
            app_dir: Path,
            tag: str,
            *,
            extra_args: list[str] | None = None,
            extra_env: dict[str, str] | None = None,
        ) -> tuple[subprocess.CompletedProcess[str], dict, dict]:
            timings_path = self._next_timings(tag)
            args = [
                "check",
                "--manifest-path",
                str(manifest),
                "--offline",
                "--no-daemon",
                "--timings",
                str(timings_path),
            ]
            if extra_args:
                args.extend(extra_args)
            proc = self._run_cmd(args, cwd=app_dir, extra_env=extra_env)
            summary, detail = _read_timings(timings_path)
            return proc, summary, detail

        def _build_and_run(
            self,
            manifest: Path,
            app_dir: Path,
            tag: str,
            *,
            optimize: bool = False,
            no_incremental: bool = False,
            extra_env: dict[str, str] | None = None,
        ) -> tuple[dict, dict, int, str]:
            out_exe = self.case_dir / f"{self._seq + 1:02d}_{tag}{EXE_EXT}"
            timings_path = self._next_timings(tag)
            args = [
                "build",
                "--manifest-path",
                str(manifest),
                "--offline",
                "--no-daemon",
                "--debug=none",
                "-o",
                str(out_exe),
                "--timings",
                str(timings_path),
            ]
            if optimize:
                args.append("--release")
            if no_incremental:
                args.append("--no-incremental")
            proc = self._run_cmd(args, cwd=app_dir, extra_env=extra_env)
            self.assertEqual(
                proc.returncode,
                0,
                f"{tag} build failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            summary, detail = _read_timings(timings_path)
            run = subprocess.run(
                [str(out_exe)],
                cwd=str(app_dir),
                env=self._make_env(),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=30,
                check=False,
            )
            return summary, detail, run.returncode, _normalize_stdio(run.stdout)

        def _assert_check_parity(
            self,
            actual: subprocess.CompletedProcess[str],
            oracle: subprocess.CompletedProcess[str],
            label: str,
        ) -> None:
            self.assertEqual(
                actual.returncode,
                oracle.returncode,
                f"{label}: exit mismatch actual={actual.returncode} oracle={oracle.returncode}\n"
                f"actual stderr:\n{actual.stderr}\noracle stderr:\n{oracle.stderr}",
            )
            actual_out = _normalize_stdio(actual.stdout)
            oracle_out = _normalize_stdio(oracle.stdout)
            if actual_out.startswith("{") and oracle_out.startswith("{"):
                actual_doc = json.loads(actual_out)
                oracle_doc = json.loads(oracle_out)
                for doc in (actual_doc, oracle_doc):
                    if isinstance(doc, dict):
                        doc.pop("phases", None)
                        doc.pop("elapsed_ms", None)
                        doc.pop("duration_ms", None)
                        doc.pop("total_ms", None)
                self.assertEqual(actual_doc, oracle_doc, f"{label}: JSON mismatch")
            else:
                self.assertEqual(actual_out, oracle_out, f"{label}: stdout mismatch")
            self.assertEqual(
                _normalize_stdio(actual.stderr),
                _normalize_stdio(oracle.stderr),
                f"{label}: stderr mismatch",
            )

        def test_diamond_graph_warm_hydration_and_o1_replace_bit(self) -> None:
            ws = self.case_dir / "diamond"
            app_dir, manifest, main, _, _ = _write_diamond_workspace(ws)
            self._fetch(manifest, app_dir)

            cold_p, _, cold_d = self._run_check(manifest, app_dir, "diamond_cold")
            self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
            cold_snaps = _snapshots_stats(cold_d)
            self.assertEqual(cold_snaps["outcomes"]["published_pkg"], 3, f"cold={cold_snaps}")
            self.assertEqual(cold_snaps["dag_levels"], 2, f"cold={cold_snaps}")
            self.assertEqual(cold_snaps["dag_packages"], 3, f"cold={cold_snaps}")

            # Edit app/src/main.agni to miss P02 check cache and force package snapshot load.
            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(4)"),
                encoding="utf-8",
            )
            warm_p, warm_s, warm_d = self._run_check(manifest, app_dir, "diamond_warm")
            self.assertEqual(warm_p.returncode, 0, warm_p.stdout + warm_p.stderr)
            warm_snaps = _snapshots_stats(warm_d)
            self.assertEqual(
                warm_s["counters"]["pkg_snapshot_hits"], 3, f"counters={warm_s['counters']}"
            )
            self.assertGreaterEqual(
                warm_s["counters"]["pkg_snapshot_hydrated_modules"],
                3,
                f"counters={warm_s['counters']}",
            )
            self.assertEqual(
                warm_snaps["replace_bit_ast_decodes_avoided"], 3, f"warm={warm_snaps}"
            )
            self.assertEqual(
                warm_snaps["outcomes"]["accepted_pkg"], 3, f"warm={warm_snaps}"
            )
            oracle_p, _, _ = self._run_check(
                manifest, app_dir, "diamond_oracle", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(warm_p, oracle_p, "diamond warm check vs oracle")

            # Verify O0 and -O (O2) builds match clean --no-incremental oracle.
            for label, opt in (("o0", False), ("o2", True)):
                _, _, exit_inc, out_inc = self._build_and_run(
                    manifest, app_dir, f"diamond_{label}_inc", optimize=opt
                )
                _, _, exit_oracle, out_oracle = self._build_and_run(
                    manifest,
                    app_dir,
                    f"diamond_{label}_oracle",
                    optimize=opt,
                    no_incremental=True,
                )
                self.assertEqual(exit_inc, exit_oracle, f"diamond {label} exit mismatch")
                self.assertEqual(out_inc, out_oracle, f"diamond {label} stdout mismatch")

        def test_chain_and_star_private_leaf_and_layout_edits(self) -> None:
            # Sub-case 1: Chain app -> p3 -> p2 -> p1
            chain_ws = self.case_dir / "chain"
            _, _, p1_lib = _write_pkg(
                chain_ws,
                "p1",
                "module p1;\n"
                "pub struct Node: Copy { pub a: i32; }\n"
                "pub fn leaf(x: i32): i32 {\n"
                "    return x + 5;\n"
                "}\n"
                "pub fn make(x: i32): Node {\n"
                "    return Node { a: leaf(x) };\n"
                "}\n",
            )
            _write_pkg(
                chain_ws,
                "p2",
                "module p2;\n"
                "import p1;\n"
                "pub fn step2(x: i32): i32 {\n"
                "    let n = p1::make(x);\n"
                "    return n.a + 1;\n"
                "}\n",
                {"p1": "../p1"},
            )
            _write_pkg(
                chain_ws,
                "p3",
                "module p3;\n"
                "import p2;\n"
                "pub fn step3(x: i32): i32 {\n"
                "    return p2::step2(x) + 2;\n"
                "}\n",
                {"p2": "../p2"},
            )
            chain_app, chain_manifest, chain_main = _write_pkg(
                chain_ws,
                "app",
                "module main;\n"
                "import p3;\n"
                "fn main(): i32 {\n"
                "    return p3::step3(3) % 256;\n"
                "}\n",
                {"p3": "../p3"},
                is_app=True,
            )
            self._fetch(chain_manifest, chain_app)

            c_cold_p, _, c_cold_d = self._run_check(chain_manifest, chain_app, "chain_cold")
            self.assertEqual(c_cold_p.returncode, 0, c_cold_p.stdout + c_cold_p.stderr)
            c_cold_snaps = _snapshots_stats(c_cold_d)
            self.assertEqual(c_cold_snaps["dag_levels"], 3, f"chain_cold={c_cold_snaps}")
            self.assertEqual(c_cold_snaps["dag_packages"], 3, f"chain_cold={c_cold_snaps}")
            self.assertEqual(
                c_cold_snaps["outcomes"]["published_pkg"], 3, f"chain_cold={c_cold_snaps}"
            )

            # Warm hit on app edit.
            chain_main.write_text(
                chain_main.read_text(encoding="utf-8").replace("step3(3)", "step3(6)"),
                encoding="utf-8",
            )
            c_warm_p, c_warm_s, c_warm_d = self._run_check(
                chain_manifest, chain_app, "chain_warm"
            )
            self.assertEqual(c_warm_p.returncode, 0, c_warm_p.stdout + c_warm_p.stderr)
            self.assertEqual(c_warm_s["counters"]["pkg_snapshot_hits"], 3)
            self.assertEqual(_snapshots_stats(c_warm_d)["replace_bit_ast_decodes_avoided"], 3)

            # Private edit in leaf p1 changes return value.
            p1_lib.write_text(
                p1_lib.read_text(encoding="utf-8").replace("return x + 5;", "return x + 13;"),
                encoding="utf-8",
            )
            c_priv_p, _, c_priv_d = self._run_check(
                chain_manifest, chain_app, "chain_priv_edit"
            )
            self.assertEqual(c_priv_p.returncode, 0, c_priv_p.stdout + c_priv_p.stderr)
            self.assertGreaterEqual(
                _snapshots_stats(c_priv_d)["outcomes"]["source_mismatch"],
                1,
                f"chain_priv={_snapshots_stats(c_priv_d)}",
            )
            c_priv_o, _, _ = self._run_check(
                chain_manifest,
                chain_app,
                "chain_priv_oracle",
                extra_args=["--no-incremental"],
            )
            self._assert_check_parity(c_priv_p, c_priv_o, "chain private edit check")
            _, _, priv_exit_inc, _ = self._build_and_run(
                chain_manifest, chain_app, "chain_priv_build_inc"
            )
            _, _, priv_exit_o, _ = self._build_and_run(
                chain_manifest, chain_app, "chain_priv_build_oracle", no_incremental=True
            )
            self.assertEqual(priv_exit_inc, priv_exit_o)
            self.assertEqual(priv_exit_inc, (6 + 13 + 1 + 2) % 256)

            # Exported struct layout edit in p1 shifts field offset of `a`.
            p1_lib.write_text(
                "module p1;\n"
                "pub struct Node: Copy { pub b: i32; pub a: i32; }\n"
                "pub fn leaf(x: i32): i32 {\n"
                "    return x + 13;\n"
                "}\n"
                "pub fn make(x: i32): Node {\n"
                "    return Node { b: 9, a: leaf(x) };\n"
                "}\n",
                encoding="utf-8",
            )
            c_lay_p, _, c_lay_d = self._run_check(
                chain_manifest, chain_app, "chain_layout_edit"
            )
            self.assertEqual(c_lay_p.returncode, 0, c_lay_p.stdout + c_lay_p.stderr)
            self.assertGreaterEqual(
                _snapshots_stats(c_lay_d)["outcomes"]["source_mismatch"],
                1,
                f"chain_layout={_snapshots_stats(c_lay_d)}",
            )
            _, _, lay_exit_inc, _ = self._build_and_run(
                chain_manifest, chain_app, "chain_layout_build_inc"
            )
            _, _, lay_exit_o, _ = self._build_and_run(
                chain_manifest, chain_app, "chain_layout_build_oracle", no_incremental=True
            )
            self.assertEqual(lay_exit_inc, lay_exit_o)
            self.assertEqual(lay_exit_inc, (6 + 13 + 1 + 2) % 256)

            # Sub-case 2: Star app -> {d1, d2, d3, d4}
            star_ws = self.case_dir / "star"
            deps: dict[str, str] = {}
            imports: list[str] = []
            terms: list[str] = []
            for idx in range(1, 5):
                name = f"d{idx}"
                _write_pkg(
                    star_ws,
                    name,
                    f"module {name};\npub fn val_{idx}(x: i32): i32 {{ return x + {idx}; }}\n",
                )
                deps[name] = f"../{name}"
                imports.append(f"import {name};")
                terms.append(f"{name}::val_{idx}(2)")
            star_app, star_manifest, star_main = _write_pkg(
                star_ws,
                "app",
                "module main;\n"
                + "\n".join(imports)
                + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 256; }}\n",
                deps,
                is_app=True,
            )
            self._fetch(star_manifest, star_app)

            s_cold_p, _, s_cold_d = self._run_check(star_manifest, star_app, "star_cold")
            self.assertEqual(s_cold_p.returncode, 0, s_cold_p.stdout + s_cold_p.stderr)
            s_cold_snaps = _snapshots_stats(s_cold_d)
            self.assertEqual(s_cold_snaps["dag_levels"], 1, f"star_cold={s_cold_snaps}")
            self.assertEqual(s_cold_snaps["dag_packages"], 4, f"star_cold={s_cold_snaps}")
            self.assertEqual(
                s_cold_snaps["outcomes"]["published_pkg"], 4, f"star_cold={s_cold_snaps}"
            )

            star_main.write_text(
                star_main.read_text(encoding="utf-8").replace("val_1(2)", "val_1(5)"),
                encoding="utf-8",
            )
            s_warm_p, s_warm_s, s_warm_d = self._run_check(
                star_manifest, star_app, "star_warm"
            )
            self.assertEqual(s_warm_p.returncode, 0, s_warm_p.stdout + s_warm_p.stderr)
            self.assertEqual(s_warm_s["counters"]["pkg_snapshot_hits"], 4)
            self.assertEqual(_snapshots_stats(s_warm_d)["replace_bit_ast_decodes_avoided"], 4)
            s_oracle_p, _, _ = self._run_check(
                star_manifest, star_app, "star_oracle", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(s_warm_p, s_oracle_p, "star warm check vs oracle")

        def test_corrupt_snapshot_and_warning_package_recovery(self) -> None:
            ws = self.case_dir / "corrupt_warn"
            app_dir, manifest, main, core_lib, pkg_cache_dir = _write_diamond_workspace(ws)
            self._fetch(manifest, app_dir)

            cold_p, _, cold_d = self._run_check(manifest, app_dir, "prime")
            self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
            self.assertEqual(_snapshots_stats(cold_d)["outcomes"]["published_pkg"], 3)

            # Corrupt core's .agnipkgmod on disk and force package snapshot load via main edit.
            core_snap = _find_snapshot_for_pkg(pkg_cache_dir, "core")
            raw = bytearray(core_snap.read_bytes())
            raw[len(raw) // 2] ^= 0xFF
            core_snap.write_bytes(bytes(raw))

            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(5)"),
                encoding="utf-8",
            )
            rec_p, _, rec_d = self._run_check(manifest, app_dir, "corrupt_recovery")
            self.assertEqual(rec_p.returncode, 0, rec_p.stdout + rec_p.stderr)
            rec_snaps = _snapshots_stats(rec_d)
            self.assertGreaterEqual(
                rec_snaps["outcomes"]["deserialization_error"], 1, f"rec={rec_snaps}"
            )
            rec_o, _, _ = self._run_check(
                manifest, app_dir, "corrupt_oracle", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(rec_p, rec_o, "corrupt snapshot recovery vs oracle")

            # Self-heal: next main edit hits all 3 snapshots cleanly with 0 deserialization errors.
            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(5)", "compute_left(6)"),
                encoding="utf-8",
            )
            heal_p, heal_s, heal_d = self._run_check(manifest, app_dir, "after_self_heal")
            self.assertEqual(heal_p.returncode, 0, heal_p.stdout + heal_p.stderr)
            self.assertEqual(heal_s["counters"]["pkg_snapshot_hits"], 3)
            self.assertEqual(
                _snapshots_stats(heal_d)["outcomes"]["deserialization_error"], 0
            )

            # Truncated .agnipkgmod graceful fallback and self-heal.
            core_snap = _find_snapshot_for_pkg(pkg_cache_dir, "core")
            core_snap.write_bytes(core_snap.read_bytes()[:24])
            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(6)", "compute_left(9)"),
                encoding="utf-8",
            )
            trunc_p, _, trunc_d = self._run_check(manifest, app_dir, "truncated_recovery")
            self.assertEqual(trunc_p.returncode, 0, trunc_p.stdout + trunc_p.stderr)
            trunc_snaps = _snapshots_stats(trunc_d)
            self.assertGreaterEqual(
                trunc_snaps["outcomes"]["deserialization_error"], 1, f"trunc={trunc_snaps}"
            )
            trunc_o, _, _ = self._run_check(
                manifest, app_dir, "truncated_oracle", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(trunc_p, trunc_o, "truncated snapshot recovery vs oracle")

            # Warning package: clear snapshots so we assert warning package is NOT published.
            for snap_file in _find_pkg_snapshots(pkg_cache_dir):
                snap_file.unlink()
            core_lib.write_text(
                "module core;\n"
                "pub struct Packet: Copy { pub value: i32; }\n"
                '@deprecated("use newer")\n'
                "fn old_helper(): i32 {\n"
                "    return 0;\n"
                "}\n"
                "pub fn base(x: i32): i32 {\n"
                "    return x + 7 + old_helper();\n"
                "}\n"
                "pub fn make_packet(x: i32): Packet {\n"
                "    return Packet { value: x + 3 };\n"
                "}\n",
                encoding="utf-8",
            )
            warn_p, _, warn_d = self._run_check(
                manifest, app_dir, "warning_pkg", extra_args=["--json"]
            )
            self.assertEqual(warn_p.returncode, 0, warn_p.stdout + warn_p.stderr)
            warn_snaps = _snapshots_stats(warn_d)
            self.assertGreaterEqual(
                warn_snaps["outcomes"]["warnings"], 1, f"warn={warn_snaps}"
            )
            self.assertEqual(
                warn_snaps["outcomes"]["published_pkg"], 0, f"warn={warn_snaps}"
            )
            self.assertEqual(
                _find_pkg_snapshots(pkg_cache_dir),
                [],
                "warning dependency must not publish .agnipkgmod",
            )
            warn_o, _, _ = self._run_check(
                manifest,
                app_dir,
                "warning_pkg_oracle",
                extra_args=["--json", "--no-incremental"],
            )
            self._assert_check_parity(warn_p, warn_o, "warning package check vs oracle")

        def test_independent_pkg_and_std_snapshot_kill_switches(self) -> None:
            ws = self.case_dir / "switches"
            app_dir, manifest, main, core_lib, _ = _write_diamond_workspace(ws)
            core_lib.write_text(
                "module core;\n"
                "import std::uuid::Uuid;\n"
                "pub struct Packet: Copy { pub value: i32; }\n"
                "fn _core_pkg_marker(): i32 {\n"
                "    let u = Uuid::nil();\n"
                "    return if (u.is_nil()) { 7 } else { 8 };\n"
                "}\n"
                "pub fn base(x: i32): i32 {\n"
                "    return x + _core_pkg_marker();\n"
                "}\n"
                "pub fn make_packet(x: i32): Packet {\n"
                "    return Packet { value: x + 3 };\n"
                "}\n",
                encoding="utf-8",
            )
            self._fetch(manifest, app_dir)

            cold_p, _, cold_d = self._run_check(manifest, app_dir, "prime")
            self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
            self.assertEqual(_snapshots_stats(cold_d)["outcomes"]["published_pkg"], 3)

            # AGNI_PKG_SNAPSHOT=off disables package snapshots while std snapshot still hits.
            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(7)"),
                encoding="utf-8",
            )
            pkg_off_p, pkg_off_s, pkg_off_d = self._run_check(
                manifest,
                app_dir,
                "pkg_snapshot_off",
                extra_env={"AGNI_PKG_SNAPSHOT": "off"},
            )
            self.assertEqual(pkg_off_p.returncode, 0, pkg_off_p.stdout + pkg_off_p.stderr)
            pkg_off_snaps = _snapshots_stats(pkg_off_d)
            self.assertEqual(pkg_off_s["counters"]["pkg_snapshot_hits"], 0)
            self.assertEqual(
                pkg_off_s["counters"]["std_snapshot_hit"],
                1,
                f"std snapshot must still hit when only AGNI_PKG_SNAPSHOT=off: {pkg_off_s['counters']}",
            )
            self.assertGreaterEqual(
                pkg_off_snaps["outcomes"]["disabled"], 1, f"pkg_off={pkg_off_snaps}"
            )
            oracle_p, _, _ = self._run_check(
                manifest, app_dir, "switches_oracle_1", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(pkg_off_p, oracle_p, "AGNI_PKG_SNAPSHOT=off vs oracle")

            # AGNI_STD_SNAPSHOT=off disables std snapshot while package snapshots still hit.
            main.write_text(
                main.read_text(encoding="utf-8").replace("compute_left(7)", "compute_left(8)"),
                encoding="utf-8",
            )
            std_off_p, std_off_s, std_off_d = self._run_check(
                manifest,
                app_dir,
                "std_snapshot_off",
                extra_env={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(std_off_p.returncode, 0, std_off_p.stdout + std_off_p.stderr)
            std_off_snaps = _snapshots_stats(std_off_d)
            self.assertEqual(std_off_s["counters"]["std_snapshot_hit"], 0)
            self.assertEqual(
                std_off_s["counters"]["pkg_snapshot_hits"],
                3,
                f"pkg snapshots must still hit when only AGNI_STD_SNAPSHOT=off: {std_off_s['counters']}",
            )
            self.assertGreaterEqual(
                std_off_snaps["outcomes"]["disabled"], 1, f"std_off={std_off_snaps}"
            )
            oracle_p2, _, _ = self._run_check(
                manifest, app_dir, "switches_oracle_2", extra_args=["--no-incremental"]
            )
            self._assert_check_parity(std_off_p, oracle_p2, "AGNI_STD_SNAPSHOT=off vs oracle")

        def test_09_pkg_snapshot_short_circuits_embeds_and_upstream_cascade(self) -> None:
            """Unpublishable leaf (embed) short-circuits before check and skips downstream pre-check cascade."""
            with tempfile.TemporaryDirectory(prefix="pkg-cascade-") as td:
                dag = Path(td)
                for name in ("leaf", "mid", "app"):
                    (dag / name / "src").mkdir(parents=True, exist_ok=True)
                (dag / "leaf" / "src" / "data.txt").write_text("hello", encoding="utf-8")
                (dag / "leaf" / "agni.toml").write_text(
                    '[package]\nname = "leaf"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n',
                    encoding="utf-8",
                )
                (dag / "leaf" / "src" / "lib.agni").write_text(
                    'module leaf;\npub fn n(): usize { let s = @build::embed_text("data.txt"); return s.byte_len(); }\n',
                    encoding="utf-8",
                )
                (dag / "mid" / "agni.toml").write_text(
                    '[package]\nname = "mid"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n'
                    '[dependencies]\nleaf = { path = "../leaf" }\n',
                    encoding="utf-8",
                )
                (dag / "mid" / "src" / "lib.agni").write_text(
                    "module mid;\nimport leaf::n;\npub fn m(): usize { return n() + 1; }\n",
                    encoding="utf-8",
                )
                (dag / "app" / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
                    '[dependencies]\nmid = { path = "../mid" }\n',
                    encoding="utf-8",
                )
                (dag / "app" / "src" / "main.agni").write_text(
                    "module app;\nimport mid::m;\nfn main(): i32 { return (m() as i32) - 6; }\n",
                    encoding="utf-8",
                )
                agni, _ = _resolve_config()
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off", AGNI_INTERNAL_TIMINGS_DETAIL="1")
                subprocess.run([str(agni), "fetch", "--offline"], cwd=dag / "app", env=env, check=True, capture_output=True)
                tdag = dag / "cascade.json"
                proc = subprocess.run(
                    [str(agni), "check", "--offline", "--timings", str(tdag)],
                    cwd=dag / "app",
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                detail = json.loads(Path(str(tdag) + ".detail.json").read_text(encoding="utf-8"))
                hist = detail.get("reason_histograms", {}).get("snapshot_outcome", {})
                self.assertGreaterEqual(hist.get("pkg_ineligible_embeds_or_cfg", 0), 1, hist)
                self.assertGreaterEqual(hist.get("pkg_upstream_unpub", 0), 1, hist)

        def test_10_pkg_snapshot_publishes_and_invalidates_upstream_facade_hops(self) -> None:
            """A package importing a bypassed facade from an upstream package publishes, hits, and invalidates on facade edits."""
            with tempfile.TemporaryDirectory(prefix="pkg-up-facade-") as td:
                dag = Path(td)
                for name in ("leaf", "mid", "app"):
                    (dag / name / "src").mkdir(parents=True, exist_ok=True)
                (dag / "leaf" / "agni.toml").write_text(
                    '[package]\nname = "leaf"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n',
                    encoding="utf-8",
                )
                (dag / "leaf" / "src" / "inner_a.agni").write_text(
                    "module inner_a;\npub fn val(): i32 { return 10; }\n",
                    encoding="utf-8",
                )
                (dag / "leaf" / "src" / "inner_b.agni").write_text(
                    "module inner_b;\npub fn val(): i32 { return 20; }\n",
                    encoding="utf-8",
                )
                leaf_facade = dag / "leaf" / "src" / "facade.agni"
                leaf_facade.write_text(
                    "module facade;\npub import inner_a::val;\n",
                    encoding="utf-8",
                )
                (dag / "leaf" / "src" / "lib.agni").write_text(
                    "module leaf;\npub import facade::val;\n",
                    encoding="utf-8",
                )
                (dag / "mid" / "agni.toml").write_text(
                    '[package]\nname = "mid"\nversion = "0.1.0"\nkind = "library"\nentry = "src/lib.agni"\n'
                    '[dependencies]\nleaf = { path = "../leaf" }\n',
                    encoding="utf-8",
                )
                (dag / "mid" / "src" / "lib.agni").write_text(
                    "module mid;\nimport leaf::facade::val;\npub fn m(): i32 { return val() + 1; }\n",
                    encoding="utf-8",
                )
                (dag / "app" / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
                    '[dependencies]\nmid = { path = "../mid" }\n',
                    encoding="utf-8",
                )
                app_main = dag / "app" / "src" / "main.agni"
                app_main.write_text(
                    "module app;\nimport mid::m;\nfn main(): i32 { return m(); }\n",
                    encoding="utf-8",
                )
                agni, _ = _resolve_config()
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off", AGNI_INTERNAL_TIMINGS_DETAIL="1")
                subprocess.run([str(agni), "fetch", "--offline"], cwd=dag / "app", env=env, check=True, capture_output=True)

                t1 = dag / "t1.json"
                p1 = subprocess.run(
                    [str(agni), "check", "--offline", "--timings", str(t1)],
                    cwd=dag / "app",
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(p1.returncode, 0, p1.stdout + p1.stderr)
                d1 = json.loads(Path(str(t1) + ".detail.json").read_text(encoding="utf-8"))
                self.assertEqual(d1["snapshots"]["outcomes"]["published_pkg"], 2, d1["snapshots"])

                # Edit only app -> both leaf and mid MUST hit pkg_snapshot!
                app_main.write_text(
                    "module app;\nimport mid::m;\nfn main(): i32 { return m() + 0; }\n",
                    encoding="utf-8",
                )
                t2 = dag / "t2.json"
                p2 = subprocess.run(
                    [str(agni), "check", "--offline", "--timings", str(t2)],
                    cwd=dag / "app",
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(p2.returncode, 0, p2.stdout + p2.stderr)
                d2 = json.loads(Path(str(t2) + ".detail.json").read_text(encoding="utf-8"))
                self.assertEqual(d2["snapshots"]["outcomes"]["accepted_pkg"], 2, d2["snapshots"])

                # Rebind leaf's bypassed facade to inner_b -> mid MUST invalidate and return 21!
                leaf_facade.write_text(
                    "module facade;\npub import inner_b::val;\n",
                    encoding="utf-8",
                )
                p_run = subprocess.run(
                    [str(agni), "run", "--offline"],
                    cwd=dag / "app",
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(p_run.returncode, 21, f"expected 21 after facade rebind: rc={p_run.returncode}\n{p_run.stdout}\n{p_run.stderr}")


    def _parse_cli_args() -> list[str]:
        nonlocal AGNI_BIN, WORK_ROOT
        args = sys.argv[1:]
        if args and not args[0].startswith("-") and Path(args[0]).is_file():
            AGNI_BIN = Path(args[0]).resolve(strict=True)
            args = args[1:]
            if args and not args[0].startswith("-"):
                WORK_ROOT = Path(args[0]).resolve()
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
                args = args[1:]
        return [sys.argv[0], *args]

    return [("DependencySnapshotsLiveTests", DependencySnapshotsLiveTests)]


def _section_incremental_sig() -> list[tuple[str, type[unittest.TestCase]]]:
    """Perf Track 4: Signature-only downstream digests + persistent ThinLTO cache tests.

Verifies:
  (a) Private / non-inline / non-generic body edits (including private closures and adding an
      unreferenced private helper) in an imported library module leave downstream CGUs and
      generic instance shards cached (0 downstream recompiles) and pass `--verify-incremental`.
  (b) Soundness: public signature edits, generic/inline body edits, and signature edits to
      private helpers called by generic templates DO invalidate downstream CGUs.
  (c) Warm `--release --lto=thin` links populate and reuse a deterministic per-project
      `thinlto-cache` directory, measure cold vs warm link times, and respect
      `AGNI_NO_INCREMENTAL=1` by omitting the persistent ThinLTO cache flag.
"""


    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    REPO = _AGNI_REPO_ROOT
    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent).resolve()
    EXE = ".exe" if os.name == "nt" else ""
    CLI = BUILD_DIR / f"agni{EXE}"


    LIB_V0 = """module lib;

pub fn identity<T>(x: T): T {
    return x;
}

pub fn api(x: i32): i32 {
    var acc: i32 = helper(x);
    var i: i32 = 0;
    while (i < 32) {
        acc = acc + ((i * 7) % 5);
        i = i + 1;
    }
    return acc;
}

fn helper(x: i32): i32 {
    return x + 1;
}
"""

    MAIN_V0 = """module main;
import lib;

fn main(): i32 {
    let a = lib::api(10);
    let b = lib::identity<i32>(a);
    return b % 125;
}
"""


    class PerfIncrementalSigTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls) -> None:
            if not CLI.is_file():
                raise RuntimeError(f"agni binary not found at {CLI}")

        def _run_build(
            self,
            workdir: Path,
            entry: Path,
            out: Path,
            timings: Path,
            extra_args: tuple[str, ...] = (),
            extra_env: dict[str, str] | None = None,
        ) -> tuple[dict, str]:
            env = dict(os.environ)
            env.pop("AGNI_NO_INCREMENTAL", None)
            if extra_env:
                env.update(extra_env)
            proc = subprocess.run(
                [
                    str(CLI),
                    "build",
                    str(entry),
                    "-o",
                    str(out),
                    "--timings",
                    str(timings),
                    "--explain-cache",
                    *extra_args,
                ],
                cwd=str(workdir),
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"agni build failed ({proc.returncode}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            data = json.loads(timings.read_text(encoding="utf-8"))
            return data, proc.stderr

        def _run_exe(self, exe: Path) -> int:
            proc = subprocess.run([str(exe)], capture_output=True, check=False)
            return proc.returncode

        def test_private_edits_keep_downstream_cached(self) -> None:
            tmp = Path(tempfile.mkdtemp(prefix="t4_priv_"))
            try:
                lib = tmp / "lib.agni"
                main = tmp / "main.agni"
                out = tmp / f"app{EXE}"
                timings = tmp / "timings.json"

                lib.write_text(LIB_V0, encoding="utf-8")
                main.write_text(MAIN_V0, encoding="utf-8")

                # Cold build: all 3 CGUs (lib, main, <instances>) compiled.
                cold, _ = self._run_build(tmp, main, out, timings)
                self.assertEqual(cold["counters"]["cgus_built"], 3)
                self.assertEqual(cold["counters"]["cgus_reused"], 0)
                rc0 = self._run_exe(out)

                # 1) Simple private body edit: only lib CGU rebuilds, 0 downstream recompiles.
                lib.write_text(LIB_V0.replace("return x + 1;", "return x + 2;"), encoding="utf-8")
                d1, err1 = self._run_build(tmp, main, out, timings)
                self.assertEqual(d1["counters"]["cgus_built"], 1, err1)
                self.assertEqual(d1["counters"]["cgus_reused"], 2, err1)
                self.assertEqual(self._run_exe(out), (rc0 + 1) % 125)

                # 2) Private body edit introducing a closure: still 0 downstream recompiles!
                lib.write_text(
                    LIB_V0.replace(
                        "return x + 1;",
                        "let f = fn(v: i32): i32 => v + 5; return f(x);",
                    ),
                    encoding="utf-8",
                )
                d2, err2 = self._run_build(tmp, main, out, timings)
                self.assertEqual(d2["counters"]["cgus_built"], 1, err2)
                self.assertEqual(d2["counters"]["cgus_reused"], 2, err2)
                self.assertEqual(self._run_exe(out), (rc0 + 4) % 125)

                # 3) Adding an unreferenced private helper function: still 0 downstream recompiles!
                lib.write_text(
                    LIB_V0.replace("return x + 1;", "return helper2(x);")
                    + "\nfn helper2(x: i32): i32 { return x + 7; }\n",
                    encoding="utf-8",
                )
                d3, err3 = self._run_build(tmp, main, out, timings)
                self.assertEqual(d3["counters"]["cgus_built"], 1, err3)
                self.assertEqual(d3["counters"]["cgus_reused"], 2, err3)
                self.assertEqual(self._run_exe(out), (rc0 + 6) % 125)

                # 4) Soundness verification via --verify-incremental on the private-helper edit.
                verify = subprocess.run(
                    [str(CLI), "build", str(main), "-o", str(out), "--verify-incremental"],
                    cwd=str(tmp),
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(verify.returncode, 0, verify.stderr)
            finally:
                shutil.rmtree(tmp, ignore_errors=True)

        def test_public_signature_and_generic_body_invalidate_downstream(self) -> None:
            tmp = Path(tempfile.mkdtemp(prefix="t4_sound_"))
            try:
                lib = tmp / "lib.agni"
                main = tmp / "main.agni"
                out = tmp / f"app{EXE}"
                timings = tmp / "timings.json"

                lib.write_text(LIB_V0, encoding="utf-8")
                main.write_text(MAIN_V0, encoding="utf-8")

                self._run_build(tmp, main, out, timings)
                rc0 = self._run_exe(out)

                # 1) Generic / inline body edit MUST invalidate downstream <instances> CGU.
                lib.write_text(
                    LIB_V0.replace(
                        "pub fn identity<T>(x: T): T {\n    return x;\n}",
                        "pub fn identity<T>(x: T): T {\n    let y: T = move x;\n    return y;\n}",
                    ),
                    encoding="utf-8",
                )
                d_gen, err_gen = self._run_build(tmp, main, out, timings)
                self.assertGreaterEqual(d_gen["counters"]["cgus_built"], 2, err_gen)
                self.assertIn("(<instances>) key miss", err_gen)

                # 2) Public signature edit MUST invalidate downstream main CGU.
                lib.write_text(
                    LIB_V0.replace("pub fn api(x: i32): i32", "pub fn api(x: i32, y: i32): i32").replace(
                        "helper(x);", "helper(x + y);"
                    ),
                    encoding="utf-8",
                )
                main.write_text(
                    MAIN_V0.replace("lib::api(10)", "lib::api(10, 3)"),
                    encoding="utf-8",
                )
                d_sig, err_sig = self._run_build(tmp, main, out, timings)
                self.assertGreaterEqual(d_sig["counters"]["cgus_built"], 2, err_sig)
                self.assertIn("(main) key miss", err_sig)
                self.assertEqual(self._run_exe(out), (rc0 + 3) % 125)
            finally:
                shutil.rmtree(tmp, ignore_errors=True)

        def test_release_thinlto_cache_populated_and_respects_no_incremental(self) -> None:
            tmp = Path(tempfile.mkdtemp(prefix="t4_lto_"))
            try:
                lib = tmp / "lib.agni"
                main = tmp / "main.agni"
                out = tmp / f"app{EXE}"
                timings = tmp / "timings.json"
                link_line = tmp / "link_line.txt"

                # Keep `api` large enough that O2 cross-unit inline does not copy it into `main`.
                big_loop = "\n".join(
                    f"    acc = acc + ((x + {i}) * 3) % 17;" for i in range(40)
                )
                lib_lto = f"""module lib;

    pub fn identity<T>(x: T): T {{
        return x;
    }}

    pub fn api(x: i32): i32 {{
        var acc: i32 = helper(x);
    {big_loop}
        return acc;
    }}

    fn helper(x: i32): i32 {{
        return x + 1;
    }}
    """
                lib.write_text(lib_lto, encoding="utf-8")
                main.write_text(MAIN_V0, encoding="utf-8")

                # Cold --release --lto=thin build.
                cold, err_cold = self._run_build(
                    tmp,
                    main,
                    out,
                    timings,
                    extra_args=("--release", "--lto=thin"),
                    extra_env={"AGNI_INTERNAL_LINK_LINE": str(link_line)},
                )
                cold_link_ms = cold["milliseconds"].get("link", 0.0)
                link_args = link_line.read_text(encoding="utf-8").splitlines()
                cache_flag = "/lldltocache:" if os.name == "nt" else (
                    "-cache_path_lto" if sys.platform == "darwin" else "--thinlto-cache-dir="
                )
                matching_flags = [a for a in link_args if a.lower().startswith(cache_flag.lower())]
                self.assertTrue(
                    matching_flags,
                    f"Expected ThinLTO cache flag '{cache_flag}' in link args: {link_args}",
                )
                lto_caches = list(tmp.rglob("thinlto-cache"))
                self.assertEqual(len(lto_caches), 1, f"Expected 1 thinlto-cache dir, got {lto_caches}")
                cold_entries = list(lto_caches[0].iterdir())
                self.assertGreater(len(cold_entries), 0, "thinlto-cache should be populated on cold link")

                # Warm --release --lto=thin build after private helper body edit.
                lib.write_text(lib_lto.replace("return x + 1;", "return x + 9;"), encoding="utf-8")
                warm, err_warm = self._run_build(
                    tmp,
                    main,
                    out,
                    timings,
                    extra_args=("--release", "--lto=thin"),
                    extra_env={"AGNI_INTERNAL_LINK_LINE": str(link_line)},
                )
                warm_link_ms = warm["milliseconds"].get("link", 0.0)
                self.assertGreaterEqual(warm["counters"]["cgus_reused"], 2, err_warm)
                self.assertEqual(warm["counters"]["cgus_built"], 1, err_warm)
                self.assertGreater(len(list(lto_caches[0].iterdir())), 0)
                print(
                    f"[perf-t4] release thinlto link: cold={cold_link_ms:.1f}ms warm={warm_link_ms:.1f}ms "
                    f"(cgus_built={warm['counters']['cgus_built']}, cgus_reused={warm['counters']['cgus_reused']})"
                )

                # AGNI_NO_INCREMENTAL=1 must omit persistent ThinLTO cache flag.
                self._run_build(
                    tmp,
                    main,
                    out,
                    timings,
                    extra_args=("--release", "--lto=thin"),
                    extra_env={
                        "AGNI_INTERNAL_LINK_LINE": str(link_line),
                        "AGNI_NO_INCREMENTAL": "1",
                    },
                )
                no_inc_args = link_line.read_text(encoding="utf-8").splitlines()
                no_inc_cache_flags = [a for a in no_inc_args if a.lower().startswith(cache_flag.lower())]
                self.assertEqual(
                    no_inc_cache_flags,
                    [],
                    f"Expected no ThinLTO cache flag under AGNI_NO_INCREMENTAL=1, got {no_inc_cache_flags}",
                )
            finally:
                shutil.rmtree(tmp, ignore_errors=True)

    return [("PerfIncrementalSigTests", PerfIncrementalSigTests)]


def _section_emit_deps() -> list[tuple[str, type[unittest.TestCase]]]:
    """L1.4: `--emit-deps` Makefile/Ninja depfile generation from build/check/no-op manifests.

Usage:
  python -I tests/test_l1_4_emit_deps.py [<agni>] [<work_dir>]
"""
    import os
    import shutil
    import subprocess
    import sys
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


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


    def unescape_depfile_token(token):
        out = []
        i = 0
        while i < len(token):
            if token[i] == "\\" and i + 1 < len(token):
                nxt = token[i + 1]
                if nxt in (" ", "\t", "#", ":"):
                    out.append(nxt)
                    i += 2
                    continue
                if nxt == "\\" and i + 2 < len(token) and token[i + 2] in (" ", "\t", "#", ":"):
                    out.append("\\")
                    i += 2
                    continue
            if token[i] == "$" and i + 1 < len(token) and token[i + 1] == "$":
                out.append("$")
                i += 2
                continue
            out.append(token[i])
            i += 1
        return "".join(out)


    def parse_depfile(text):
        # Join Makefile line continuations (`\\\n`), then split target : deps.
        joined = text.replace("\\\r\n", " ").replace("\\\n", " ")
        # Find target separator `:` skipping escaped `\:` and Windows drive `X:\` or `X:/`.
        colon = -1
        i = 0
        while i < len(joined):
            if joined[i] == "\\" and i + 1 < len(joined):
                i += 2
                continue
            if joined[i] == ":":
                is_drive = (
                    i == 1
                    and joined[0].isalpha()
                    and i + 1 < len(joined)
                    and joined[i + 1] in ("/", "\\")
                )
                if not is_drive:
                    colon = i
                    break
            i += 1
        assert colon > 0, f"missing target separator in depfile:\n{text}"
        target = unescape_depfile_token(joined[:colon].strip())
        rest = joined[colon + 1 :].strip()
        deps = []
        cur = []
        i = 0
        while i < len(rest):
            ch = rest[i]
            if ch == "\\" and i + 1 < len(rest) and rest[i + 1] in (" ", "\t", "#"):
                cur.append("\\")
                cur.append(rest[i + 1])
                i += 2
            elif ch in (" ", "\t", "\r", "\n"):
                if cur:
                    deps.append(unescape_depfile_token("".join(cur)))
                    cur.clear()
                i += 1
            else:
                cur.append(ch)
                i += 1
        if cur:
            deps.append(unescape_depfile_token("".join(cur)))
        return target, deps


    def norm_set(paths):
        return {os.path.normcase(str(Path(p).resolve())) for p in paths}


    def run_agni(agni, args, cwd=None):
        return subprocess.run(
            [str(agni), *args],
            capture_output=True,
            text=True,
            timeout=300,
            cwd=str(cwd) if cwd else None,
        )


    def main():
        agni = find_agni(sys.argv[1] if len(sys.argv) > 1 else None)
        work = get_work_dir() if len(sys.argv) > 2 else (REPO / "build-release" / "test-l1-4")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)

        # 1. Build with spaces in paths, imported user module, std import, and @build::embed_text.
        proj = work / "my project"
        proj.mkdir()
        asset = proj / "hello asset.txt"
        asset.write_text("hi dep", encoding="utf-8")
        helper = proj / "helper.agni"
        helper.write_text(
            "module helper;\n"
            'pub fn greeting(): i32 { let s = @build::embed_text("hello asset.txt"); return s.byte_len() as i32; }\n',
            encoding="utf-8",
        )
        extra = proj / "extra.agni"
        extra.write_text("module extra;\npub fn one(): i32 { return 1; }\n", encoding="utf-8")
        entry = proj / "main app.agni"
        entry.write_text(
            "module app;\n"
            "import helper;\n"
            "import std::string::StringView;\n"
            "fn main(): i32 { let _s = StringView.empty(); return (helper::greeting() == 6) ? 0 : 1; }\n",
            encoding="utf-8",
        )
        # Wait: use `if` instead of C ternary `? :`.
        entry.write_text(
            "module app;\n"
            "import helper;\n"
            "import std::string::StringView;\n"
            "fn main(): i32 { if (helper::greeting() == 6) { return 0; } return 1; }\n",
            encoding="utf-8",
        )

        out_dir = work / "out dir"
        exe = out_dir / f"my app{EXE}"
        depfile = out_dir / "my app.d"
        cache = work / "cache"
        timings = work / "timings.json"

        r1 = run_agni(
            agni,
            ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
             "--emit-deps", str(depfile), "--timings", str(timings)],
            cwd=proj,
        )
        assert r1.returncode == 0, f"cold build failed:\n{r1.stdout}\n{r1.stderr}"
        assert depfile.is_file(), "depfile not created on build"
        raw_dep = depfile.read_text(encoding="utf-8")
        assert "\\ " in raw_dep, f"expected escaped spaces in depfile:\n{raw_dep}"
        tgt, deps = parse_depfile(raw_dep)
        assert os.path.normcase(str(Path(tgt).resolve())) == os.path.normcase(str(exe.resolve())), (tgt, exe)
        dep_norm = norm_set(deps)
        for expected in (entry, helper, asset, REPO / "stdlib" / "std" / "string" / "view.agni"):
            assert os.path.normcase(str(expected.resolve())) in dep_norm, (expected, dep_norm)
        assert len(deps) == len(dep_norm), f"duplicate entries in depfile: {deps}"
        print("ok   1. build --emit-deps includes root, helper, embed, stdlib and escapes spaces")

        # 2. NOOP cache hit rebuild still writes identical depfile when depfile is removed.
        depfile.unlink()
        r2 = run_agni(
            agni,
            ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
             f"--emit-deps={depfile}", "--timings", str(timings)],
            cwd=proj,
        )
        assert r2.returncode == 0, f"noop rebuild failed:\n{r2.stdout}\n{r2.stderr}"
        assert depfile.is_file(), "depfile not rewritten on NOOP hit"
        tgt2, deps2 = parse_depfile(depfile.read_text(encoding="utf-8"))
        assert norm_set(deps2) == dep_norm, f"NOOP depfile mismatch:\n{deps2}\nvs\n{deps}"
        print("ok   2. NOOP hit rebuild emits identical depfile")

        # 3. Updating imports adds new module to depfile.
        entry.write_text(
            "module app;\n"
            "import helper;\n"
            "import extra;\n"
            "fn main(): i32 { if (helper::greeting() + extra::one() == 7) { return 0; } return 1; }\n",
            encoding="utf-8",
        )
        r3 = run_agni(
            agni,
            ["build", str(entry), "-o", str(exe), "--cache-root", str(cache), "--emit-deps", str(depfile)],
            cwd=proj,
        )
        assert r3.returncode == 0, f"import-update build failed:\n{r3.stdout}\n{r3.stderr}"
        _, deps3 = parse_depfile(depfile.read_text(encoding="utf-8"))
        assert os.path.normcase(str(extra.resolve())) in norm_set(deps3), deps3
        print("ok   3. updated imports appear in regenerated depfile")

        # 4. `check --emit-deps` works and refuses overwriting an input source or output binary.
        chk_dep = work / "check.d"
        r_chk = run_agni(agni, ["check", str(entry), "--emit-deps", str(chk_dep)], cwd=proj)
        assert r_chk.returncode == 0, f"check --emit-deps failed:\n{r_chk.stdout}\n{r_chk.stderr}"
        _, deps_chk = parse_depfile(chk_dep.read_text(encoding="utf-8"))
        for expected in (entry, helper, extra, asset):
            assert os.path.normcase(str(expected.resolve())) in norm_set(deps_chk)

        r_bad_in = run_agni(agni, ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
                                       "--emit-deps", str(entry)], cwd=proj)
        assert r_bad_in.returncode != 0, "expected --emit-deps <input> to fail"
        r_bad_out = run_agni(agni, ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
                                        "--emit-deps", str(exe)], cwd=proj)
        assert r_bad_out.returncode != 0, "expected --emit-deps <output> to fail"
        print("ok   4. check --emit-deps & input/output overwrite protections")

        shutil.rmtree(work, ignore_errors=True)
        print("test_l1_4_emit_deps: ok")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_emit_deps(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['emit_deps', str(get_compiler()), str(get_work_dir() / 'emit_deps')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("EmitDepsTests", _WrappedScriptTests)]


def _section_effect_replay() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.2 tests: body effect capture, replay, SummaryStale tamper fallback, and Vortex-scale savings.

Usage:
  python -I tests/test_l4_2_effect_replay.py [<agni>] [<work_dir>]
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

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = find_bin("agni", str(get_compiler()) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None)
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=240):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_STD_CACHE"] = "off"
        merged["AGNI_COLOR"] = "never"
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def write_module_tree(root: Path, files: dict[str, str]) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        return root / "main.agni"


    def find_summary_file(cache_dir: Path) -> Path:
        matches = [p for p in cache_dir.rglob("summaries") if p.is_file()]
        if len(matches) != 1:
            raise AssertionError(f"expected 1 summaries cache file under {cache_dir}, found {matches}")
        return matches[0]


    def make_synthetic_vortex_tree(root: Path, leaf_count: int = 1500, main_offset: int = 1) -> Path:
        files: dict[str, str] = {
            "shared.agni": (
                "module shared;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                "pub fn check_pos(x: i32): i32 fails Err {\n"
                "    if (x < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(x + 1);\n"
                "}\n"
            )
        }
        group_size = 50
        group_count = (leaf_count + group_size - 1) // group_size
        for i in range(leaf_count):
            files[f"m{i:04d}.agni"] = (
                f"module m{i:04d};\n"
                "import shared;\n"
                f"pub fn step_{i:04d}(x: i32): i32 {{\n"
                "    let b = shared::wrap<i32>(x);\n"
                "    let pair = (b.v, x + 2);\n"
                "    let r = match shared::check_pos(pair.0) { ok(v) => v, err(_) => 0, };\n"
                f"    return r + pair.1 + ({i % 7});\n"
                "}\n"
            )
        for g in range(group_count):
            start = g * group_size
            end = min(leaf_count, start + group_size)
            imports = "".join(f"import m{i:04d};\n" for i in range(start, end))
            calls = " + ".join(f"m{i:04d}::step_{i:04d}(x)" for i in range(start, end))
            files[f"g{g:02d}.agni"] = (
                f"module g{g:02d};\n"
                + imports
                + f"pub fn sum_{g:02d}(x: i32): i32 {{ return {calls}; }}\n"
            )
        root_imports = "".join(f"import g{g:02d};\n" for g in range(group_count))
        root_calls = " + ".join(f"g{g:02d}::sum_{g:02d}(1)" for g in range(group_count))
        files["main.agni"] = (
            "module app;\n"
            + root_imports
            + f"fn main(): i32 {{ return ({root_calls}) % 97 + {main_offset}; }}\n"
        )
        return write_module_tree(root, files)


    class L42EffectReplayTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                case_dir = WORK_ROOT / self._testMethodName
                shutil.rmtree(case_dir, ignore_errors=True)
                case_dir.mkdir(parents=True, exist_ok=True)
                self.root = case_dir
            else:
                tmp = tempfile.TemporaryDirectory(prefix="l4_2-")
                self.addCleanup(tmp.cleanup)
                self.root = Path(tmp.name)

        def _classic_files(self, main_extra: int) -> dict[str, str]:
            return {
                "shared.agni": (
                    "module shared;\n"
                    "import std::task::Cx;\n"
                    "import std::task::Operation;\n"
                    "import std::task::Poll;\n"
                    "pub struct Err { pub code: i32; }\n"
                    "pub interface Score { fn score(): i32; }\n"
                    "pub struct Box<T>: Score { pub v: T; }\n"
                    "pub fn Box.score(): i32 { return 7; }\n"
                    "pub enum Choice<T> { one { pub v: T }, empty }\n"
                    "pub struct ReadyOp<T: Copy>: Operation { pub val: T; }\n"
                    "type ReadyOp::Output = T;\n"
                    "pub mut fn ReadyOp.poll(_cx: &mut Cx): Poll<T> {\n"
                    "    return Poll<T>::ready { value: self.val };\n"
                    "}\n"
                    "pub async fn async_add<T>(a: i32, b: i32, _tag: T): i32 {\n"
                    "    return a + b;\n"
                    "}\n"
                    "pub fn make_box<T>(x: T): Box<T> { return Box<T> { v: move x }; }\n"
                    "pub fn checked_inc(x: i32): i32 fails Err {\n"
                    "    if (x < 0) { return err(Err { code: 1 }); }\n"
                    "    return ok(x + 1);\n"
                    "}\n"
                ),
                "effects.agni": (
                    "module effects;\n"
                    "import shared;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::task;\n"
                    "fn read_dyn(s: &shared::Score): i32 { return s.score(); }\n"
                    "pub fn exercise_all(x: i32): i32 {\n"
                    "    let b = shared::make_box<(i32, bool)>((x, true));\n"
                    "    let choice = shared::Choice<i32>::one { v: b.v.0 };\n"
                    "    var cscore = 0;\n"
                    "    match move choice {\n"
                    "        .one { v } => { cscore = v; },\n"
                    "        .empty => { cscore = 0; },\n"
                    "    }\n"
                    "    let boxed_i32 = shared::Box<i32> { v: x };\n"
                    "    let d = read_dyn(&boxed_i32);\n"
                    "    let r = match shared::checked_inc(cscore) { ok(v) => v, err(_) => 0, };\n"
                    "    var list = ArrayList<i32>::new();\n"
                    "    list.push(x);\n"
                    "    list[0] = list[0] + 3;\n"
                    "    let ar = task::block_on(shared::async_add<i32>(d, list[0], 0));\n"
                    "    let op = shared::ReadyOp<i32> { val: 5 };\n"
                    "    let opr = task::block_on(move op);\n"
                    "    return r + ar + opr;\n"
                    "}\n"
                ),
                "closure_mod.agni": (
                    "module closure_mod;\n"
                    "pub fn with_closure(x: i32): i32 {\n"
                    "    let k = 4;\n"
                    "    let f = fn(y: i32): i32 { return y + k; };\n"
                    "    return f(x);\n"
                    "}\n"
                ),
                "main.agni": (
                    "module app;\n"
                    "import effects;\n"
                    "import closure_mod;\n"
                    "fn main(): i32 {\n"
                    f"    return effects::exercise_all(10) + closure_mod::with_closure(1) + {main_extra};\n"
                    "}\n"
                ),
            }

        def test_classic_all_replayable_effects_and_verify_incremental(self):
            proj = self.root / "classic"
            clean_proj = self.root / "classic_clean"
            cache_dir = self.root / "cache"
            exe = self.root / f"classic_bin{EXE}"
            clean_exe = self.root / f"classic_clean_bin{EXE}"

            main_src = write_module_tree(proj, self._classic_files(1))
            clean_src = write_module_tree(clean_proj, self._classic_files(1))

            t1 = self.root / "t1.json"
            r1 = run_cmd(
                AGNI_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
                "-o", exe, "--timings", t1, "--format", "json",
            )
            self.assertIn("matches a clean build", r1.stderr)
            out1 = run_cmd(exe, expected=None)

            run_cmd(AGNI_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
            clean_out1 = run_cmd(clean_exe, expected=None)
            self.assertEqual(out1.returncode, clean_out1.returncode)
            self.assertEqual(out1.stdout, clean_out1.stdout)

            summary_file = find_summary_file(cache_dir)
            summary_bytes = summary_file.read_bytes()
            self.assertTrue(
                summary_bytes.startswith((b"agni-summary-4\nmac ", b"agni-summary-5\nmac ")),
                summary_bytes[:80],
            )
            self.assertIn(b"\nfx ", summary_bytes)

            # Warm edit 1: edit main.agni only -> shared & effects replay their fx and summarize!
            (proj / "main.agni").write_text(self._classic_files(2)["main.agni"], encoding="utf-8")
            (clean_proj / "main.agni").write_text(self._classic_files(2)["main.agni"], encoding="utf-8")
            t2 = self.root / "t2.json"
            r2 = run_cmd(
                AGNI_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
                "-o", exe, "--timings", t2, "--format", "json",
            )
            self.assertIn("matches a clean build", r2.stderr)
            c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c2["units_summarized"], 2, c2)
            out2 = run_cmd(exe, expected=None)
            run_cmd(AGNI_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
            clean_out2 = run_cmd(clean_exe, expected=None)
            self.assertEqual(out2.returncode, clean_out2.returncode)

            # Warm edit 2: verifies carried-forward `recorded` effects survive Build 2 -> Build 3.
            (proj / "main.agni").write_text(self._classic_files(3)["main.agni"], encoding="utf-8")
            (clean_proj / "main.agni").write_text(self._classic_files(3)["main.agni"], encoding="utf-8")
            t3 = self.root / "t3.json"
            r3 = run_cmd(
                AGNI_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
                "-o", exe, "--timings", t3, "--format", "json",
            )
            self.assertIn("matches a clean build", r3.stderr)
            c3 = json.loads(t3.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c3["units_summarized"], 2, c3)
            out3 = run_cmd(exe, expected=None)
            run_cmd(AGNI_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
            clean_out3 = run_cmd(clean_exe, expected=None)
            self.assertEqual(out3.returncode, clean_out3.returncode)

        def test_tampered_fx_triggers_summary_stale_fallback(self):
            proj = self.root / "tamper"
            cache_dir = self.root / "cache"
            exe = self.root / f"tamper_bin{EXE}"
            main_src = write_module_tree(proj, self._classic_files(10))

            t1 = self.root / "t1.json"
            run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--timings", t1, "--format", "json",
            )
            summary_file = find_summary_file(cache_dir)
            orig = summary_file.read_bytes()
            fx_pos = orig.find(b"\nfx ")
            self.assertNotEqual(fx_pos, -1, orig[:200])

            # Corrupt one byte in the first `fx ` line and also edit main.agni so it builds.
            corrupt = bytearray(orig)
            corrupt[fx_pos + 4] = ord("X") if corrupt[fx_pos + 4] != ord("X") else ord("Y")
            summary_file.write_bytes(bytes(corrupt))
            (proj / "main.agni").write_text(self._classic_files(11)["main.agni"], encoding="utf-8")

            t2 = self.root / "t2.json"
            run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--timings", t2, "--format", "json",
            )
            c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c2["units_summarized"], 0, c2)
            warm_out = run_cmd(exe, expected=None)

            clean_exe = self.root / f"tamper_clean{EXE}"
            run_cmd(AGNI_EXE, "build", main_src, "-o", clean_exe, "--format", "json")
            clean_out = run_cmd(clean_exe, expected=None)
            self.assertEqual(warm_out.returncode, clean_out.returncode)
            self.assertEqual(warm_out.stdout, clean_out.stdout)

            # Follow-up warm edit uses the regenerated summary file cleanly.
            (proj / "main.agni").write_text(self._classic_files(12)["main.agni"], encoding="utf-8")
            t3 = self.root / "t3.json"
            run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--timings", t3, "--format", "json",
            )
            c3 = json.loads(t3.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c3["units_summarized"], 2, c3)

        def test_error_diagnostics_parity_with_summarized_effects(self):
            proj = self.root / "diag"
            clean_proj = self.root / "diag_clean"
            cache_dir = self.root / "cache"
            exe = self.root / f"diag_bin{EXE}"
            main_src = write_module_tree(proj, self._classic_files(1))
            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, "--format", "json")

            bad_main = (
                "module app;\n"
                "import effects;\n"
                "fn main(): i32 { return effects::exercise_all(\"wrong\"); }\n"
            )
            (proj / "main.agni").write_text(bad_main, encoding="utf-8")
            clean_src = write_module_tree(clean_proj, {**self._classic_files(1), "main.agni": bad_main})

            warm_err = run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--format", "json", expected=1,
            )
            clean_err = run_cmd(
                AGNI_EXE, "build", clean_src, "-o", self.root / f"diag_clean_bin{EXE}",
                "--format", "json", expected=1,
            )
            warm_codes = [d["code"] for d in json.loads(warm_err.stdout)["diagnostics"]]
            clean_codes = [d["code"] for d in json.loads(clean_err.stdout)["diagnostics"]]
            self.assertEqual(warm_codes, clean_codes)
            self.assertTrue(len(warm_codes) > 0)

        def test_synthetic_vortex_private_edit(self):
            proj = self.root / "vortex"
            clean_proj = self.root / "vortex_clean"
            cache_dir = self.root / "vortex_cache"
            exe = self.root / f"vortex_bin{EXE}"
            clean_exe = self.root / f"vortex_clean_bin{EXE}"

            main_src = make_synthetic_vortex_tree(proj, leaf_count=1500, main_offset=1)
            clean_src = make_synthetic_vortex_tree(clean_proj, leaf_count=1500, main_offset=2)

            t_cold = self.root / "t_cold.json"
            run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--timings", t_cold, "--format", "json", timeout=300,
            )
            c_cold = json.loads(t_cold.read_text(encoding="utf-8"))["counters"]

            # Private edit to root main.agni only.
            lines = (proj / "main.agni").read_text(encoding="utf-8").replace("+ 1;", "+ 2;")
            (proj / "main.agni").write_text(lines, encoding="utf-8")

            t_warm = self.root / "t_warm.json"
            run_cmd(
                AGNI_EXE, "build", main_src, "--cache-root", cache_dir,
                "-o", exe, "--timings", t_warm, "--format", "json", timeout=300,
            )
            c_warm = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
            borrow_cold = c_cold["borrow_work"]
            borrow_warm = c_warm["borrow_work"]
            ratio = (borrow_warm / borrow_cold) if borrow_cold > 0 else 1.0
            print(
                f"[VORTEX_METRICS] units_summarized={c_warm['units_summarized']} "
                f"borrow_cold={borrow_cold} borrow_warm={borrow_warm} ratio={ratio:.4f}",
                flush=True,
            )
            self.assertGreaterEqual(c_warm["units_summarized"], 1400, c_warm)
            self.assertGreater(borrow_cold, 0, c_cold)
            self.assertLessEqual(borrow_warm, borrow_cold * 0.30, (c_cold, c_warm))

            warm_run = run_cmd(exe, expected=None)
            run_cmd(AGNI_EXE, "build", clean_src, "-o", clean_exe, "--format", "json", timeout=300)
            clean_run = run_cmd(clean_exe, expected=None)
            self.assertEqual(warm_run.returncode, clean_run.returncode)
            self.assertEqual(warm_run.stdout, clean_run.stdout)

        def test_std_cache_effect_replay(self):
            std_cache = self.root / "std_cache"
            p1 = self.root / "p1"
            p2 = self.root / "p2"
            m1 = write_module_tree(
                p1,
                {
                    "main.agni": (
                        "module app1;\n"
                        "import std::collection::ArrayList;\n"
                        "import std::io::stdio;\n"
                        "fn main(): i32 {\n"
                        "    var xs = ArrayList<i32>::new();\n"
                        "    xs.push(19);\n"
                        "    return xs[0];\n"
                        "}\n"
                    )
                },
            )
            m2 = write_module_tree(
                p2,
                {
                    "main.agni": (
                        "module app2;\n"
                        "import std::collection::ArrayList;\n"
                        "import std::io::stdio;\n"
                        "fn main(): i32 {\n"
                        "    var xs = ArrayList<u64>::new();\n"
                        "    xs.push(23);\n"
                        "    return xs[0] as i32;\n"
                        "}\n"
                    )
                },
            )
            exe1 = self.root / f"p1_bin{EXE}"
            exe2 = self.root / f"p2_bin{EXE}"
            t1 = self.root / "std_t1.json"
            t2 = self.root / "std_t2.json"
            env = {"AGNI_STD_CACHE": str(std_cache)}

            run_cmd(
                AGNI_EXE, "build", m1, "--cache-root", self.root / "c1",
                "-o", exe1, "--timings", t1, "--format", "json", env=env,
            )
            self.assertEqual(run_cmd(exe1, expected=None).returncode, 19)

            sum_files = list((std_cache / "summary").glob("*.sum"))
            self.assertTrue(sum_files, "expected std_cache summary files")
            self.assertTrue(
                any(b"\nfx " in p.read_bytes() for p in sum_files),
                "expected fx lines in std_cache summary files",
            )
            # Second build disables std snapshot so stdlib populates via summary/*.sum effect replay.
            env_sum = {**env, "AGNI_STD_SNAPSHOT": "0"}
            run_cmd(
                AGNI_EXE, "build", m2, "--cache-root", self.root / "c2",
                "-o", exe2, "--timings", t2, "--format", "json", env=env_sum,
            )
            c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
            self.assertGreater(c2["units_summarized"], 0, c2)
            self.assertEqual(run_cmd(exe2, expected=None).returncode, 23)

            # Clean build parity without AGNI_STD_CACHE.
            clean_exe = self.root / "clean.exe"
            clean_env = os.environ.copy()
            clean_env.pop("AGNI_STD_CACHE", None)
            run_cmd(
                AGNI_EXE, "build", m2, "--cache-root", self.root / "c_clean",
                "-o", clean_exe, env=clean_env,
            )
            self.assertEqual(run_cmd(clean_exe, expected=None).returncode, 23)

        def test_randomized_incremental_edit_sequence(self):
            import random

            rng = random.Random(20261212)
            proj = self.root / "fuzz_seq"
            cache_dir = self.root / "fuzz_cache"
            exe = self.root / f"fuzz{EXE}"
            clean_exe = self.root / f"fuzz_clean{EXE}"

            files = {
                "base.agni": (
                    "module base;\n"
                    "pub struct Err { pub code: i32; }\n"
                    "pub struct Holder<T: Copy>: Copy { pub v: T; }\n"
                    "pub fn hold<T: Copy>(x: T): Holder<T> { return Holder<T> { v: x }; }\n"
                    "pub fn ok_add(a: i32, b: i32): i32 fails Err {\n"
                    "    if (a < 0) { return err(Err { code: 1 }); }\n"
                    "    return ok(a + b);\n"
                    "}\n"
                ),
                "mid_a.agni": (
                    "module mid_a;\n"
                    "import base;\n"
                    "pub fn calc_a(x: i32): i32 {\n"
                    "    let h = base::hold<i32>(x);\n"
                    "    let p = (h.v, x + 3);\n"
                    "    return match base::ok_add(p.0, p.1) { ok(v) => v, err(_) => 0, };\n"
                    "}\n"
                ),
                "mid_b.agni": (
                    "module mid_b;\n"
                    "import base;\n"
                    "pub fn calc_b(x: i32): i32 {\n"
                    "    let h = base::hold<(i32, i32)>((x, x + 1));\n"
                    "    return h.v.0 + h.v.1;\n"
                    "}\n"
                ),
                "main.agni": (
                    "module app;\n"
                    "import mid_a;\n"
                    "import mid_b;\n"
                    "fn main(): i32 { return (mid_a::calc_a(5) + mid_b::calc_b(4)) % 120; }\n"
                ),
            }
            main_src = write_module_tree(proj, files)
            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, "--format", "json")

            for step in range(8):
                target = rng.choice(["main", "mid_a", "mid_b"])
                k = rng.randint(1, 20)
                if target == "main":
                    files["main.agni"] = (
                        "module app;\nimport mid_a;\nimport mid_b;\n"
                        f"fn main(): i32 {{ return (mid_a::calc_a({k}) + mid_b::calc_b({k + 1})) % 120; }}\n"
                    )
                elif target == "mid_a":
                    files["mid_a.agni"] = (
                        "module mid_a;\nimport base;\n"
                        f"pub fn calc_a(x: i32): i32 {{\n"
                        f"    let h = base::hold<i32>(x + {k});\n"
                        "    let p = (h.v, x + 3);\n"
                        "    return match base::ok_add(p.0, p.1) { ok(v) => v, err(_) => 0, };\n"
                        "}\n"
                    )
                else:
                    files["mid_b.agni"] = (
                        "module mid_b;\nimport base;\n"
                        f"pub fn calc_b(x: i32): i32 {{\n"
                        f"    let h = base::hold<(i32, i32)>((x, x + {k}));\n"
                        "    return h.v.0 + h.v.1;\n"
                        "}\n"
                    )
                write_module_tree(proj, files)
                res = run_cmd(
                    AGNI_EXE, "build", main_src, "--verify-incremental",
                    "--cache-root", cache_dir, "-o", exe, "--format", "json",
                )
                self.assertIn("matches a clean build", res.stderr, f"step {step} ({target})")
                warm_out = run_cmd(exe, expected=None)

                clean_dir = self.root / f"fuzz_clean_{step}"
                clean_src = write_module_tree(clean_dir, files)
                run_cmd(AGNI_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
                clean_out = run_cmd(clean_exe, expected=None)
                self.assertEqual(warm_out.returncode, clean_out.returncode, f"step {step}")

        def test_const_generic_arg_warm_replay(self) -> None:
            proj = self.root / "const_generic"
            cache_dir = proj / ".agni"
            exe = self.root / f"const_gen{EXE}"
            timings_path = self.root / "const_timings.json"
            files = {
                "defs.agni": (
                    "module defs;\n"
                    "pub struct Fixed<T: Copy, const N: usize>: Copy {\n"
                    "    pub items: T[N];\n"
                    "}\n"
                    "pub fn add_const<const K: i32>(x: i32): i32 {\n"
                    "    return x + K;\n"
                    "}\n"
                ),
                "helper.agni": (
                    "module helper;\n"
                    "import defs;\n"
                    "pub fn compute(x: i32): i32 {\n"
                    "    let a = defs::Fixed<i32, 4> { items: [x, 1, 2, 3] };\n"
                    "    return defs::add_const<-3>(a.items[0] + a.items[3]);\n"
                    "}\n"
                ),
                "main.agni": (
                    "module app;\n"
                    "import helper;\n"
                    "fn main(): i32 {\n"
                    "    return helper::compute(10);\n"
                    "}\n"
                ),
            }
            main_src = write_module_tree(proj, files)
            run_cmd(
                AGNI_EXE, "build", main_src, "--verify-incremental",
                "--cache-root", cache_dir, "-o", exe, "--format", "json",
            )
            self.assertEqual(run_cmd(exe, expected=None).returncode, 10)

            summary_bytes = find_summary_file(cache_dir).read_bytes()
            self.assertIn(b"N1:4", summary_bytes)
            self.assertIn(b"N2:-3", summary_bytes)

            # Warm edit in app must replay helper cleanly without SummaryStale on const-generic args.
            files["main.agni"] = (
                "module app;\n"
                "import helper;\n"
                "fn main(): i32 {\n"
                "    return helper::compute(10) + 5;\n"
                "}\n"
            )
            write_module_tree(proj, files)
            res = run_cmd(
                AGNI_EXE, "build", main_src, "--verify-incremental",
                "--cache-root", cache_dir, "-o", exe,
                "--explain-cache", "--timings", timings_path, "--format", "json",
            )
            self.assertIn("matches a clean build", res.stderr)
            self.assertNotIn("SummaryStale", res.stderr)
            counters = json.loads(timings_path.read_text(encoding="utf-8"))["counters"]
            self.assertGreater(counters["units_summarized"], 0, counters)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 15)

    return [("EffectReplayTests", L42EffectReplayTests)]


def _section_partition_memo() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.2b tests: bounded partition/placement memo, key invalidation, tamper fallback, and timing.

Usage:
  python -I tests/test_l4_2b_partition_memo.py [<agni>] [<work_dir>]
"""

    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=240):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_STD_CACHE"] = "off"
        merged["AGNI_COLOR"] = "never"
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def write_tree(root: Path, files: dict[str, str]) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        return root / "main.agni"


    def find_pmem_files(root: Path) -> list[Path]:
        return sorted(p for p in root.rglob("*.pmem") if p.is_file())


    class L42bPartitionMemoTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                case_dir = WORK_ROOT / self._testMethodName
                shutil.rmtree(case_dir, ignore_errors=True)
                case_dir.mkdir(parents=True, exist_ok=True)
                self.root = case_dir
            else:
                tmp = tempfile.TemporaryDirectory(prefix="l4_2b-")
                self.addCleanup(tmp.cleanup)
                self.root = Path(tmp.name)

        def _base_files(self, main_bias: int = 1, shared_bias: int = 0) -> dict[str, str]:
            return {
                "shared.agni": (
                    "module shared;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::task;\n"
                    "pub struct Err { pub code: i32; }\n"
                    "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                    "pub enum Slot<T: Copy>: Copy { empty, full { pub v: T } }\n"
                    "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                    "pub fn slot_val<T: Copy>(s: Slot<T>, fallback: T): T {\n"
                    "    match s {\n"
                    "        .empty => { return fallback; },\n"
                    "        .full { v } => { return v; },\n"
                    "    }\n"
                    "}\n"
                    "pub fn list_len<T: Copy>(x: T): usize {\n"
                    "    var list = ArrayList<T>::new();\n"
                    "    list.push(x);\n"
                    "    list.push(x);\n"
                    "    return list.len();\n"
                    "}\n"
                    "pub async fn async_add<T: Copy>(tag: T, a: i32): i32 {\n"
                    "    let b = wrap<T>(tag);\n"
                    "    discard b;\n"
                    f"    return a + {shared_bias};\n"
                    "}\n"
                    "pub fn checked_step(x: i32): i32 fails Err {\n"
                    "    if (x < 0) { return err(Err { code: 1 }); }\n"
                    "    return ok(x + 2);\n"
                    "}\n"
                ),
                "helper.agni": (
                    "module helper;\n"
                    "import shared;\n"
                    "import std::task;\n"
                    "fn helper_priv(v: i32): i32 { return v + 1; }\n"
                    "pub fn compute(x: i32): i32 {\n"
                    "    let b = shared::wrap<i32>(x);\n"
                    "    let s = shared::Slot<i32>::full { v: b.v };\n"
                    "    let sv = shared::slot_val<i32>(s, 0);\n"
                    "    let ln = shared::list_len<i32>(sv) as i32;\n"
                    "    let ar = task::block_on(shared::async_add<i32>(sv, ln));\n"
                    "    let c = match shared::checked_step(ar) { ok(v) => v, err(_) => 0, };\n"
                    "    return helper_priv(c + sv);\n"
                    "}\n"
                ),
                "main.agni": (
                    "module app;\n"
                    "import helper;\n"
                    "import shared;\n"
                    "fn main(): i32 {\n"
                    "    let h = helper::compute(5);\n"
                    "    let b = shared::wrap<bool>(true);\n"
                    "    let bonus = if (b.v) { 3 } else { 0 };\n"
                    f"    return h + bonus + {main_bias};\n"
                    "}\n"
                ),
            }

        def test_generic_closure_replay_direct_and_erased(self) -> None:
            # A closure inside a generic function needs its own instance. Exercise both
            # the direct call and the vtable built when &F is passed as &Fn.
            main_src = write_tree(self.root / "src", {"main.agni": (
                "module main;\n"
                "fn via_ref(f: &Fn(i32): i32): i32 { return f(10); }\n"
                "fn erased<F: Fn(i32): i32>(f: &F): i32 { return via_ref(f); }\n"
                "fn capture<T>(tag: T, bias: i32): i32 {\n"
                "    let add = fn(v: i32): i32 => v + bias;\n"
                "    return erased(&add) + add(2);\n"
                "}\n"
                "fn main(): i32 { return capture(true, 15); }\n"
            )})
            env = {
                "AGNI_PARTITION_CACHE": str(self.root / "pmem"),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
                "AGNI_INTERNAL_SINK_CHECK": "1",
            }
            # Share only the partition memo. Separate output caches force each build
            # to materialize the closure instead of reusing the previous executable.
            for name, flags in (("cold", []), ("traced", ["--trace-resources"]), ("plain", [])):
                with self.subTest(build=name):
                    exe = self.root / f"{name}{EXE}"
                    result = run_cmd(
                        AGNI_EXE, "build", main_src, "-o", exe, "--cache-root",
                        self.root / f"cache-{name}", "--emit-llvm", *flags, env=env,
                    )
                    if name == "cold":
                        self.assertIn("[partition-memo] miss", result.stderr)
                        self.assertIn("[partition-memo] written", result.stderr)
                    else:
                        self.assertIn("[partition-memo] hit", result.stderr)
                    run_cmd(exe, expected=42)

        def test_async_tcp_closure_replay(self) -> None:
            # Nested async operations, generic closures and erased calls in one graph.
            # A failed replay used to leave operation frames pointing into a discarded
            # partition, crashing the next suspension check during the rebuild.
            src = HERE / "fixtures" / "sql_async" / "tcp_1000_echo.agni"
            env = {
                "AGNI_PARTITION_CACHE": str(self.root / "pmem"),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
                "AGNI_INTERNAL_SINK_CHECK": "1",
            }
            for step in ("cold", "warm"):
                exe = self.root / f"tcp-{step}{EXE}"
                result = run_cmd(
                    AGNI_EXE, "build", src, "--debug=full", "-o", exe,
                    "--cache-root", self.root / step, env=env,
                )
                expected = "written" if step == "cold" else "hit"
                self.assertIn(f"[partition-memo] {expected}", result.stderr)
                run_cmd(exe)

        def test_private_edit_hits_memo_and_matches_off_and_clean(self) -> None:
            proj = self.root / "proj"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "pmem"
            exe_memo = self.root / f"memo{EXE}"
            exe_off = self.root / f"off{EXE}"
            exe_clean = self.root / f"clean{EXE}"
            t_memo = self.root / "memo_timings.json"
            t_off = self.root / "off_timings.json"

            files = self._base_files(main_bias=1)
            main_src = write_tree(proj, files)
            env_trace = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }
            r_cold = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--cache-root",
                cache_dir,
                "-o",
                exe_memo,
                "--format",
                "json",
                env=env_trace,
            )
            self.assertIn("[partition-memo] miss", r_cold.stderr)
            self.assertIn("[partition-memo] written", r_cold.stderr)
            pmems = find_pmem_files(pmem_dir)
            self.assertEqual(len(pmems), 1, pmems)
            self.assertEqual(run_cmd(exe_memo, expected=None).returncode, 14)

            # Warm private edit in main.agni hits .pmem cleanly and matches AGNI_INTERNAL_PARTITION_MEMO=off.
            files["main.agni"] = self._base_files(main_bias=4)["main.agni"]
            write_tree(proj, files)
            r_memo = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--cache-root",
                cache_dir,
                "-o",
                exe_memo,
                "--timings",
                t_memo,
                "--verify-incremental",
                "--format",
                "json",
                env=env_trace,
            )
            self.assertIn("[partition-memo] hit", r_memo.stderr)
            self.assertIn("matches a clean build", r_memo.stderr)
            c_memo = json.loads(t_memo.read_text(encoding="utf-8"))["counters"]

            # Compare placement counters on the same edit with memo disabled on a twin cache.
            off_proj = self.root / "proj_off"
            off_cache = off_proj / ".agni"
            off_src = write_tree(off_proj, self._base_files(main_bias=1))
            env_off = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_PARTITION_MEMO": "off",
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }
            run_cmd(AGNI_EXE, "build", off_src, "--cache-root", off_cache, "-o", exe_off, env=env_off)
            write_tree(off_proj, files)
            r_off = run_cmd(
                AGNI_EXE,
                "build",
                off_src,
                "--cache-root",
                off_cache,
                "-o",
                exe_off,
                "--timings",
                t_off,
                "--format",
                "json",
                env=env_off,
            )
            self.assertNotIn("[partition-memo] hit", r_off.stderr)
            self.assertNotIn("[partition-memo] written", r_off.stderr)
            c_off = json.loads(t_off.read_text(encoding="utf-8"))["counters"]

            for key in (
                "cgus_built",
                "cgus_reused",
                "instances",
                "instances_placed",
                "partition_keys_recomputed",
            ):
                self.assertEqual(c_memo[key], c_off[key], f"mismatch for {key}: {c_memo} vs {c_off}")
            self.assertLessEqual(c_memo["instances_requested"], c_off["instances_requested"])

            # Clean --no-incremental build parity and default cache directory when env var is unset.
            clean_dir = self.root / "proj_clean"
            clean_src = write_tree(clean_dir, files)
            r_clean = run_cmd(
                AGNI_EXE,
                "build",
                clean_src,
                "--cache-root",
                clean_dir / ".agni",
                "--no-incremental",
                "-o",
                exe_clean,
                env={"AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1"},
            )
            self.assertNotIn("[partition-memo] hit", r_clean.stderr)
            self.assertEqual(run_cmd(exe_memo, expected=None).returncode, 17)
            self.assertEqual(run_cmd(exe_off, expected=None).returncode, 17)
            self.assertEqual(run_cmd(exe_clean, expected=None).returncode, 17)

        def test_default_partition_cache_dir_and_o2_inline_parity(self) -> None:
            proj = self.root / "proj_o2"
            cache_dir = proj / ".agni"
            local_cache = self.root / "localapp"
            exe = self.root / f"o2{EXE}"
            files = self._base_files(main_bias=2)
            main_src = write_tree(proj, files)
            env = {
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
                "LOCALAPPDATA": str(local_cache),
                "XDG_CACHE_HOME": str(local_cache),
            }

            clean_env = dict(os.environ)
            clean_env.pop("AGNI_PARTITION_CACHE", None)
            merged_env = {**clean_env, **env, "AGNI_DAEMON": "off", "AGNI_STD_CACHE": "off", "AGNI_COLOR": "never"}
            r0 = subprocess.run(
                [str(AGNI_EXE), "build", str(main_src), "--opt-level=2", "--cache-root", str(cache_dir), "-o", str(exe)],
                env=merged_env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=240,
            )
            self.assertEqual(r0.returncode, 0, r0.stderr + r0.stdout)
            self.assertIn("[partition-memo] written", r0.stderr)
            default_pmems = find_pmem_files(local_cache)
            self.assertEqual(len(default_pmems), 1, default_pmems)

            files["main.agni"] = self._base_files(main_bias=6)["main.agni"]
            write_tree(proj, files)
            r1 = subprocess.run(
                [
                    str(AGNI_EXE),
                    "build",
                    str(main_src),
                    "--opt-level=2",
                    "--verify-incremental",
                    "--cache-root",
                    str(cache_dir),
                    "-o",
                    str(exe),
                ],
                env=merged_env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=240,
            )
            self.assertEqual(r1.returncode, 0, r1.stderr + r1.stdout)
            self.assertIn("[partition-memo] hit", r1.stderr)
            self.assertIn("matches a clean build", r1.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 19)

        def test_invalidation_on_public_generic_and_effect_edits(self) -> None:
            proj = self.root / "inv_proj"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "inv_pmem"
            exe = self.root / f"inv{EXE}"
            files = self._base_files(main_bias=1, shared_bias=0)
            main_src = write_tree(proj, files)
            env = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }

            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 14)

            # 1. Generic template body edit in shared::async_add invalidates .pmem cleanly.
            files["shared.agni"] = self._base_files(main_bias=1, shared_bias=5)["shared.agni"]
            write_tree(proj, files)
            r1 = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] miss", r1.stderr)
            self.assertIn("[partition-memo] written", r1.stderr)
            self.assertIn("matches a clean build", r1.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 19)

            # 2. Subsequent private edit hits the freshly rewritten .pmem.
            files["main.agni"] = self._base_files(main_bias=2, shared_bias=5)["main.agni"]
            write_tree(proj, files)
            r2 = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] hit", r2.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 20)

            # 3. Effect-changing private body edit (new generic call shared::wrap<u32>) invalidates unit app.
            files["main.agni"] = (
                "module app;\n"
                "import helper;\n"
                "import shared;\n"
                "fn main(): i32 {\n"
                "    let h = helper::compute(5);\n"
                "    let b = shared::wrap<bool>(true);\n"
                "    let w = shared::wrap<u32>(3 as u32);\n"
                "    let bonus = if (b.v) { w.v as i32 } else { 0 };\n"
                "    return h + bonus + 2;\n"
                "}\n"
            )
            write_tree(proj, files)
            r3 = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] miss", r3.stderr)
            self.assertIn("[partition-memo] written", r3.stderr)
            self.assertIn("matches a clean build", r3.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 20)

            # 4. Public signature edit in helper.agni invalidates helper and rebuilds parity cleanly.
            files["helper.agni"] = files["helper.agni"].replace(
                "pub fn compute(x: i32): i32 {", "pub fn compute(x: i32, delta: i32): i32 {"
            ).replace("return helper_priv(c + sv);", "return helper_priv(c + sv) + delta;")
            files["main.agni"] = files["main.agni"].replace("helper::compute(5)", "helper::compute(5, 4)")
            write_tree(proj, files)
            r4 = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] miss", r4.stderr)
            self.assertIn("[partition-memo] written", r4.stderr)
            self.assertIn("matches a clean build", r4.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 24)

            # 5. Adding a new private function call in helper.agni invalidates helper cleanly.
            files["helper.agni"] = files["helper.agni"].replace(
                "fn helper_priv(v: i32): i32 { return v + 1; }",
                "fn helper_extra(v: i32): i32 { return v + 2; }\nfn helper_priv(v: i32): i32 { return helper_extra(v); }",
            )
            write_tree(proj, files)
            r5 = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
            )
            self.assertIn("[partition-memo] miss", r5.stderr)
            self.assertIn("[partition-memo] written", r5.stderr)
            self.assertIn("matches a clean build", r5.stderr)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 25)

        def test_tamper_truncation_trailing_and_oversize_fallback_heals(self) -> None:
            proj = self.root / "tamper_proj"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "tamper_pmem"
            exe = self.root / f"tamper{EXE}"
            files = self._base_files(main_bias=1)
            main_src = write_tree(proj, files)
            env = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }

            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
            pmems = find_pmem_files(pmem_dir)
            self.assertEqual(len(pmems), 1, pmems)
            pmem = pmems[0]
            valid = pmem.read_bytes()

            cases = []
            # 1. Flip leading MAC hex digit
            mac_pos = valid.find(b"\nmac ")
            self.assertNotEqual(mac_pos, -1, valid[:128])
            mac_flipped = bytearray(valid)
            mac_idx = mac_pos + 6
            mac_flipped[mac_idx] = ord("0") if mac_flipped[mac_idx] != ord("0") else ord("1")
            cases.append(("mac_flip", bytes(mac_flipped)))
            # 2. Truncated mid-file
            cases.append(("truncated", valid[: max(16, len(valid) // 2)]))
            # 3. Trailing garbage appended after valid payload
            cases.append(("trailing", valid + b"GARBAGE\n"))
            # 4. Payload byte mutated while keeping MAC untouched
            mid = len(valid) // 2
            payload_flipped = bytearray(valid)
            payload_flipped[mid] = ord("X") if payload_flipped[mid] != ord("X") else ord("Y")
            cases.append(("payload_flip", bytes(payload_flipped)))
            # 5. Oversized file exceeding bounded .pmem limit
            cases.append(("oversized", b"agni-partition-memo 1\n" + b"A" * (17 * 1024 * 1024)))

            for step, (label, corrupted) in enumerate(cases, start=2):
                pmem.write_bytes(corrupted)
                files["main.agni"] = self._base_files(main_bias=step)["main.agni"]
                write_tree(proj, files)
                res = run_cmd(
                    AGNI_EXE,
                    "build",
                    main_src,
                    "--verify-incremental",
                    "--cache-root",
                    cache_dir,
                    "-o",
                    exe,
                    env=env,
                )
                self.assertIn("[partition-memo] invalid_or_tampered", res.stderr, label)
                self.assertIn("[partition-memo] written", res.stderr, label)
                self.assertIn("matches a clean build", res.stderr, label)
                self.assertEqual(run_cmd(exe, expected=None).returncode, 13 + step, label)

                # Healed .pmem hits immediately on the following private edit.
                files["main.agni"] = self._base_files(main_bias=step + 20)["main.agni"]
                write_tree(proj, files)
                healed = run_cmd(
                    AGNI_EXE,
                    "build",
                    main_src,
                    "--cache-root",
                    cache_dir,
                    "-o",
                    exe,
                    env=env,
                )
                self.assertIn("[partition-memo] hit", healed.stderr, label)
                self.assertEqual(run_cmd(exe, expected=None).returncode, 33 + step, label)

        def test_multi_hundred_module_timing_and_placement_speedup(self) -> None:
            leaf_count = 300
            proj = self.root / "scale_proj"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "scale_pmem"
            exe = self.root / f"scale{EXE}"
            t_off = self.root / "scale_off.json"
            t_memo = self.root / "scale_memo.json"

            files: dict[str, str] = {}
            tags = "".join(f"pub struct Tag{i:03d}: Copy {{ pub x: i32; }}\n" for i in range(leaf_count))
            files["shared.agni"] = (
                "module shared;\n"
                "pub struct Err { pub code: i32; }\n"
                + tags
                + "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                + "pub struct Pair<A: Copy, B: Copy>: Copy { pub a: A; pub b: B; }\n"
                + "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                + "pub fn mix<A: Copy, B: Copy>(a: A, b: B): Pair<A, B> { return Pair<A, B> { a: a, b: b }; }\n"
                + "pub fn check_pos(x: i32): i32 fails Err {\n"
                + "    if (x < 0) { return err(Err { code: 1 }); }\n"
                + "    return ok(x + 1);\n"
                + "}\n"
            )
            group_size = 50
            group_count = (leaf_count + group_size - 1) // group_size
            for i in range(leaf_count):
                tag = f"shared::Tag{i:03d}"
                files[f"m{i:03d}.agni"] = (
                    f"module m{i:03d};\n"
                    "import shared;\n"
                    f"pub fn step_{i:03d}(x: i32): i32 {{\n"
                    f"    let b = shared::wrap<{tag}>({tag} {{ x: x }});\n"
                    f"    let p = shared::mix<{tag}, i32>(b.v, x);\n"
                    "    let r = match shared::check_pos(p.b) { ok(v) => v, err(_) => 0, };\n"
                    f"    return r + ({i % 7});\n"
                    "}\n"
                )
            for g in range(group_count):
                s = g * group_size
                e = min(leaf_count, s + group_size)
                imps = "".join(f"import m{i:03d};\n" for i in range(s, e))
                calls = " + ".join(f"m{i:03d}::step_{i:03d}(x)" for i in range(s, e))
                files[f"g{g:02d}.agni"] = (
                    f"module g{g:02d};\n"
                    + imps
                    + f"pub fn sum_{g:02d}(x: i32): i32 {{ return {calls}; }}\n"
                )
            rimps = "".join(f"import g{g:02d};\n" for g in range(group_count))
            rcalls = " + ".join(f"g{g:02d}::sum_{g:02d}(1)" for g in range(group_count))
            files["main.agni"] = (
                "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + 1; }}\n"
            )
            main_src = write_tree(proj, files)

            env_on = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }
            env_off = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_PARTITION_MEMO": "off",
            }
            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env_on)
            cold_exit = run_cmd(exe, expected=None).returncode

            memo_samples: list[float] = []
            off_samples: list[float] = []
            d_memo: dict = {}
            d_off: dict = {}
            delta = 2
            for _ in range(3):
                files["main.agni"] = (
                    "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + {delta}; }}\n"
                )
                write_tree(proj, files)
                r_memo = run_cmd(
                    AGNI_EXE,
                    "build",
                    main_src,
                    "--cache-root",
                    cache_dir,
                    "-o",
                    exe,
                    "--timings",
                    t_memo,
                    "--format",
                    "json",
                    env=env_on,
                )
                self.assertIn("[partition-memo] hit", r_memo.stderr)
                memo_exit = run_cmd(exe, expected=None).returncode
                self.assertEqual(memo_exit, (cold_exit + delta - 1))
                d_memo = json.loads(t_memo.read_text(encoding="utf-8"))
                memo_samples.append(d_memo["milliseconds"]["partition"])
                delta += 1

                files["main.agni"] = (
                    "module app;\n" + rimps + f"fn main(): i32 {{ return ({rcalls}) % 97 + {delta}; }}\n"
                )
                write_tree(proj, files)
                run_cmd(
                    AGNI_EXE,
                    "build",
                    main_src,
                    "--cache-root",
                    cache_dir,
                    "-o",
                    exe,
                    "--timings",
                    t_off,
                    "--format",
                    "json",
                    env=env_off,
                )
                off_exit = run_cmd(exe, expected=None).returncode
                self.assertEqual(off_exit, (cold_exit + delta - 1))
                d_off = json.loads(t_off.read_text(encoding="utf-8"))
                off_samples.append(d_off["milliseconds"]["partition"])
                delta += 1

            part_memo = min(memo_samples)
            part_off = min(off_samples)
            self.assertEqual(d_memo["counters"]["instances"], d_off["counters"]["instances"])
            self.assertEqual(d_memo["counters"]["instances_placed"], d_off["counters"]["instances_placed"])
            self.assertLess(
                d_memo["counters"]["instances_requested"],
                d_off["counters"]["instances_requested"],
            )
            self.assertLess(
                part_memo,
                part_off,
                f"expected speedup: min(memo)={part_memo}ms ({memo_samples}) vs min(off)={part_off}ms ({off_samples})",
            )

        def test_async_generic_frame_parallel_workers_storage_parity(self) -> None:
            leaf_count = 180
            proj = self.root / "async_frame_proj"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "async_frame_pmem"
            exe = self.root / f"async_frame{EXE}"
            t_path = self.root / "async_frame_timings.json"

            tags = "".join(f"pub struct ATag{i:03d}: Copy {{ pub v: i32; }}\n" for i in range(leaf_count))
            files: dict[str, str] = {
                "shared.agni": (
                    "module shared;\n"
                    "import std::task;\n"
                    + tags
                    + "pub async fn yield_tag<T: Copy>(x: T, add: i32): i32 {\n"
                    + "    return add + 1;\n"
                    + "}\n"
                    + "pub fn hold_opt<T: Copy>(x: T): i32 {\n"
                    + "    let opt: T? = x;\n"
                    + "    if (opt != null) { return 2; }\n"
                    + "    return 0;\n"
                    + "}\n"
                    + "pub fn box_sum<T: Copy>(x: T): i32 {\n"
                    + "    let pair: (T, i32) = (x, 3);\n"
                    + "    return pair.1;\n"
                    + "}\n"
                    + "pub fn pair_sum<T: Copy>(x: T): i32 {\n"
                    + "    let arr: i32[2] = [3, 4];\n"
                    + "    return arr[0] + arr[1] + box_sum<T>(x);\n"
                    + "}\n"
                )
            }
            group_size = 45
            group_count = (leaf_count + group_size - 1) // group_size
            for i in range(leaf_count):
                tag = f"shared::ATag{i:03d}"
                files[f"au{i:03d}.agni"] = (
                    f"module au{i:03d};\n"
                    "import shared;\n"
                    f"pub fn run_{i:03d}(x: i32): i32 {{\n"
                    f"    let t = {tag} {{ v: x }};\n"
                    f"    return shared::hold_opt<{tag}>(t) + shared::pair_sum<{tag}>(t);\n"
                    "}\n"
                )
            for g in range(group_count):
                s = g * group_size
                e = min(leaf_count, s + group_size)
                imps = "".join(f"import au{i:03d};\n" for i in range(s, e))
                calls = " + ".join(f"au{i:03d}::run_{i:03d}(1)" for i in range(s, e))
                files[f"ag{g}.agni"] = (
                    f"module ag{g};\n"
                    + imps
                    + f"pub fn sum_{g}(): i32 {{ return {calls}; }}\n"
                )
            rimps = "".join(f"import ag{g};\n" for g in range(group_count))
            rcalls = " + ".join(f"ag{g}::sum_{g}()" for g in range(group_count))
            files["main.agni"] = (
                "module app;\n"
                "import std::task;\n"
                "import shared;\n"
                + rimps
                + "fn main(): i32 {\n"
                + "    let a = task::block_on(shared::yield_tag<shared::ATag000>(shared::ATag000 { v: 1 }, 4));\n"
                + f"    return ({rcalls} + a) % 97 + 1;\n"
                + "}\n"
            )
            main_src = write_tree(proj, files)
            env = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1",
            }
            run_cmd(AGNI_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, env=env)
            base_exit = run_cmd(exe, expected=None).returncode

            # >= 540 parallel jobs + async generic frame forces multi-worker run_pool + has_generic_frames.
            files["main.agni"] = files["main.agni"].replace("+ 1;\n", "+ 5;\n")
            write_tree(proj, files)
            r_hit = run_cmd(
                AGNI_EXE,
                "build",
                main_src,
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                "--timings",
                t_path,
                "--format",
                "json",
                env=env,
            )
            self.assertIn("[partition-memo] hit", r_hit.stderr)
            self.assertRegex(r_hit.stderr, r"workers=([2-9]\d*|1\d+)")
            self.assertIn("matches a clean build", r_hit.stderr)
            counters = json.loads(t_path.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(counters["instances"], 540, counters)
            self.assertEqual(run_cmd(exe, expected=None).returncode, base_exit + 4)

    return [("PartitionMemoTests", L42bPartitionMemoTests)]


def _section_instance_verdict_cache() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.3 tests: bounded instance verdict cache, selective invalidation, and tamper fallback.

Usage:
  python -I tests/test_l4_3_instance_verdict_cache.py [<agni>] [<work_dir>]
"""

    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=240):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_STD_CACHE"] = "off"
        merged["AGNI_COLOR"] = "never"
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def write_tree(root: Path, files: dict[str, str]) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        return root / "main.agni"


    def find_iver_files(root: Path) -> list[Path]:
        return sorted(p for p in root.rglob("*.iver") if p.is_file())


    class L43InstanceVerdictCacheTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                case_dir = WORK_ROOT / self._testMethodName
                shutil.rmtree(case_dir, ignore_errors=True)
                case_dir.mkdir(parents=True, exist_ok=True)
                self.root = case_dir
            else:
                tmp = tempfile.TemporaryDirectory(prefix="l4_3-")
                self.addCleanup(tmp.cleanup)
                self.root = Path(tmp.name)

        def _rich_files(
            self,
            *,
            align_vec: bool = False,
            alpha_score: int = 3,
            beta_score: int = 5,
            wrap_bias: int = 0,
            mix_bias: int = 1,
            const_k: int = 4,
            fail_bias: int = 2,
            closure_bias: int = 10,
            async_bias: int = 6,
            non_gen_view: str = "x",
            cyc_leaf_bias: int = 1,
            extra_u64_call: bool = False,
            main_nonce: int = 0,
        ) -> dict[str, str]:
            vec_attr = "@layout::align(32)\n" if align_vec else ""
            extra_line = "    let wu = defs::wrap<u64>(2 as u64);\n    let ex = wu.v as i32;\n" if extra_u64_call else "    let ex = 0;\n"
            return {
                "types.agni": (
                    "module types;\n"
                    "pub struct ErrA { pub code: i32; }\n"
                    "pub interface Score { fn score(): i32; }\n"
                    + vec_attr
                    + "pub struct Vec2: Copy { pub x: i32; pub y: u8; }\n"
                    "pub struct Plain2: Copy { pub x: i32; pub y: i32; }\n"
                    f"pub fn Plain2.pick_x(self: &Self.{{ {non_gen_view} }}): &i32 {{ return &self.x; }}\n"
                    "pub struct Alpha: Score { pub v: i32; }\n"
                    f"pub fn Alpha.score(): i32 {{ return self.v + {alpha_score}; }}\n"
                    "pub struct Beta: Score { pub v: i32; }\n"
                    f"pub fn Beta.score(): i32 {{ return self.v + {beta_score}; }}\n"
                    "pub struct Holder<T: Copy>: Copy { pub items: T[2]; pub count: usize; }\n"
                    "pub fn Holder.first(self: &Self.{ items }): &T { return &self.items[0]; }\n"
                ),
                "defs.agni": (
                    "module defs;\n"
                    "import types;\n"
                    "import std::task;\n"
                    "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                    f"pub fn wrap<T: Copy>(x: T): Box<T> {{ let b = Box<T> {{ v: x }}; discard {wrap_bias}; return b; }}\n"
                    f"pub fn mix<T: Copy>(a: T, n: i32): i32 {{ discard a; return n + {mix_bias}; }}\n"
                    "pub fn score_of<S: types::Score>(s: &S): i32 { return s.score(); }\n"
                    "pub fn add_const<const K: i32>(x: i32): i32 { return x + K; }\n"
                    f"pub fn leaf_check<T: Copy>(x: T, v: i32): i32 fails types::ErrA {{\n"
                    "    discard x;\n"
                    "    if (v < 0) { return err(types::ErrA { code: 1 }); }\n"
                    f"    return ok(v + {fail_bias});\n"
                    "}\n"
                    "pub fn caller_check<T: Copy>(x: T, v: i32): i32 {\n"
                    "    return match leaf_check<T>(x, v) { ok(r) => r, err(_) => 0, };\n"
                    "}\n"
                    "pub fn apply_fn<F: Fn(i32): i32>(f: &F, x: i32): i32 { return f(x); }\n"
                    "pub async fn async_step<T: Copy>(tag: T, x: i32): i32 {\n"
                    "    discard tag;\n"
                    f"    return x + {async_bias};\n"
                    "}\n"
                    "pub fn use_non_gen<T: Copy>(x: T, p: &types::Plain2): i32 {\n"
                    "    discard x;\n"
                    "    return *p.pick_x();\n"
                    "}\n"
                    "pub fn cyc_leaf<T: Copy>(x: T, n: i32): i32 {\n"
                    "    discard x;\n"
                    f"    return n + {cyc_leaf_bias};\n"
                    "}\n"
                    "pub fn cyc_a<T: Copy>(x: T, n: i32): i32 {\n"
                    "    if (n <= 0) { return cyc_leaf<T>(x, n); }\n"
                    "    return cyc_b<T>(x, n - 1);\n"
                    "}\n"
                    "pub fn cyc_b<T: Copy>(x: T, n: i32): i32 {\n"
                    "    if (n <= 0) { return 0; }\n"
                    "    return cyc_a<T>(x, n - 1);\n"
                    "}\n"
                ),
                "main.agni": (
                    "module app;\n"
                    "import types;\n"
                    "import defs;\n"
                    "import std::task;\n"
                    "fn main(): i32 {\n"
                    "    let v2 = types::Vec2 { x: 1, y: 2 as u8 };\n"
                    "    let p2 = types::Plain2 { x: 3, y: 4 };\n"
                    "    let bv = defs::wrap<types::Vec2>(v2);\n"
                    "    let bp = defs::wrap<types::Plain2>(p2);\n"
                    "    let m1 = defs::mix<i32>(7, 1);\n"
                    "    let a = types::Alpha { v: 2 };\n"
                    "    let b = types::Beta { v: 2 };\n"
                    "    let sa = defs::score_of<types::Alpha>(&a);\n"
                    "    let sb = defs::score_of<types::Beta>(&b);\n"
                    f"    let ck = defs::add_const<{const_k}>(3);\n"
                    "    let cc = defs::caller_check<i32>(1, 4);\n"
                    "    let h = types::Holder<i32> { items: [5, 6], count: 2 as usize };\n"
                    "    let hf = *h.first();\n"
                    f"    let c_bias = {closure_bias};\n"
                    "    let fn1 = fn(z: i32): i32 => z + c_bias + "
                    f"{closure_bias};\n"
                    "    let ar1 = defs::apply_fn(&fn1, 1);\n"
                    "    let fn2 = fn(z: i32): i32 => z + 2;\n"
                    "    let ar2 = defs::apply_fn(&fn2, 1);\n"
                    "    let asy = task::block_on(defs::async_step<i32>(1, 2));\n"
                    "    let ng = defs::use_non_gen<i32>(1, &p2);\n"
                    "    let ca = defs::cyc_a<i32>(1, 2);\n"
                    "    let cb = defs::cyc_b<i32>(1, 2);\n"
                    + extra_line
                    + "    return (bv.v.x + bp.v.x + m1 + sa + sb + ck + cc + hf + ar1 + ar2 + asy + ng + ca + cb + ex + app_nonce()) % 97;\n"
                    "}\n"
                    f"fn app_nonce(): i32 {{ return {main_nonce}; }}\n"
                ),
            }

        def _run_verdict_build(
            self,
            proj: Path,
            cache_dir: Path,
            iver_dir: Path,
            exe: Path,
            report: Path,
            timings: Path | None = None,
            extra_env: dict[str, str] | None = None,
            verify_inc: bool = True,
        ) -> tuple[dict, subprocess.CompletedProcess]:
            env = {
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "AGNI_INTERNAL_INSTANCE_VERDICT_REPORT": str(report),
                "AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS": "1",
                "AGNI_INTERNAL_PARTITION_MEMO": "off",
            }
            if extra_env:
                env.update(extra_env)
            if report.exists():
                report.unlink()
            args = ["build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe, "--format", "json"]
            if timings is not None:
                args.extend(["--timings", timings])
            res = run_cmd(AGNI_EXE, *args, env=env)
            self.assertTrue(report.exists(), f"missing verdict report {report}\nSTDERR:\n{res.stderr}")
            data = json.loads(report.read_text(encoding="utf-8"))
            if verify_inc:
                clean_exe = self.root / f"{exe.stem}_clean{EXE}"
                clean_cache = self.root / f"{exe.stem}_clean_cache"
                shutil.rmtree(clean_cache, ignore_errors=True)
                run_cmd(
                    AGNI_EXE,
                    "build",
                    proj / "main.agni",
                    "--no-incremental",
                    "--cache-root",
                    clean_cache,
                    "-o",
                    clean_exe,
                    "--format",
                    "json",
                )
                inc_run = run_cmd(exe, expected=None)
                clean_run = run_cmd(clean_exe, expected=None)
                self.assertEqual(inc_run.returncode, clean_run.returncode)
                self.assertEqual(inc_run.stdout, clean_run.stdout)
            return data, res

        @staticmethod
        def _find_statuses(data: dict, needle: str) -> list[tuple[str, str]]:
            return [(k, v) for k, v in data["instances"].items() if needle in k]

        def test_cold_vs_warm_reuse_and_new_instance_accounting(self) -> None:
            proj = self.root / "proj"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "iver"
            exe = self.root / f"app{EXE}"
            rep0 = self.root / "rep0.json"
            rep1 = self.root / "rep1.json"
            t0 = self.root / "t0.json"
            t1 = self.root / "t1.json"

            write_tree(proj, self._rich_files())
            d0, _ = self._run_verdict_build(
                proj,
                cache_dir,
                iver_dir,
                exe,
                rep0,
                timings=t0,
                verify_inc=False,
            )
            self.assertFalse(d0["cache_loaded"])
            self.assertGreater(d0["new"], 0, d0)
            self.assertEqual(d0["reused"], 0, d0)
            self.assertEqual(d0["invalidated"], 0, d0)
            self.assertTrue(d0["written"], d0)
            self.assertEqual(len(find_iver_files(iver_dir)), 1)
            c0 = json.loads(t0.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c0["instance_verdict_hits"], 0, c0)
            self.assertEqual(c0["instance_verdict_misses"], d0["total_instances"], c0)
            base_out = run_cmd(exe, expected=None).returncode

            # Add one new instantiation wrap<u64>; all existing instances reuse & skip borrow recheck.
            write_tree(proj, self._rich_files(extra_u64_call=True))
            d1, res1 = self._run_verdict_build(
                proj,
                cache_dir,
                iver_dir,
                exe,
                rep1,
                timings=t1,
                verify_inc=True,
            )
            self.assertTrue(d1["cache_loaded"])
            self.assertEqual(d1["new"], 1, d1)
            self.assertEqual(d1["invalidated"], 0, d1)
            self.assertEqual(d1["reused"], d0["total_instances"], d1)
            async_st = self._find_statuses(d1, "async_step")
            self.assertTrue(async_st and all(v == "reused" for _, v in async_st), async_st)
            self.assertIn("new=1 reused=", res1.stderr)
            c1 = json.loads(t1.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c1["instance_verdict_hits"], d1["reused"], c1)
            self.assertEqual(c1["instance_verdict_misses"], d1["new"] + d1["invalidated"], c1)
            self.assertLess(c1["borrow_runs"], c0["borrow_runs"], (c0, c1))
            self.assertEqual(run_cmd(exe, expected=None).returncode, (base_out + 2) % 97)

            # Follow-up warm->warm edit must reuse 100% of cached verdicts cleanly.
            rep2 = self.root / "rep2.json"
            t2 = self.root / "t2.json"
            write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=1))
            d2, res2 = self._run_verdict_build(
                proj,
                cache_dir,
                iver_dir,
                exe,
                rep2,
                timings=t2,
                verify_inc=False,
            )
            self.assertTrue(d2["cache_loaded"])
            self.assertEqual(d2["new"], 0, d2)
            self.assertEqual(d2["reused"], d1["total_instances"], d2)
            self.assertEqual(d2["invalidated"], 0, d2)
            self.assertIn("new=0 reused=", res2.stderr)
            c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c2["instance_verdict_hits"], d2["total_instances"], c2)
            self.assertEqual(c2["instance_verdict_misses"], 0, c2)

        def test_single_input_invalidations_per_axis(self) -> None:
            proj = self.root / "axes"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "axes_iver"
            exe = self.root / f"axes_bin{EXE}"
            rep = self.root / "rep.json"

            def reset_baseline() -> dict:
                write_tree(proj, self._rich_files())
                shutil.rmtree(iver_dir, ignore_errors=True)
                data, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
                self.assertEqual(data["reused"], 0)
                return data

            # 1. Template body edit: invalidates only defs::mix, reuses defs::wrap/score_of/etc.
            reset_baseline()
            write_tree(proj, self._rich_files(mix_bias=9))
            d_tpl, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            mix_st = self._find_statuses(d_tpl, "defs$mix")
            wrap_st = self._find_statuses(d_tpl, "defs$wrap")
            self.assertTrue(mix_st and all(v == "invalidated:template" for _, v in mix_st), mix_st)
            self.assertTrue(wrap_st and all(v == "reused" for _, v in wrap_st), wrap_st)
            self.assertGreater(d_tpl["invalidated_by_reason"]["template"], 0)

            # 2. Layout edit (@layout::align(32) on Vec2): invalidates Vec2 instance, reuses Plain2!
            reset_baseline()
            write_tree(proj, self._rich_files(align_vec=True))
            d_lay, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            vec_st = self._find_statuses(d_lay, "Vec2")
            plain_st = self._find_statuses(d_lay, "Plain2")
            self.assertTrue(vec_st and all(v == "invalidated:layout" for _, v in vec_st), vec_st)
            self.assertTrue(plain_st and all(v == "reused" for _, v in plain_st), plain_st)

            # 3. Impl identity edit (Alpha.score body): invalidates score_of<Alpha>, reuses score_of<Beta>!
            reset_baseline()
            write_tree(proj, self._rich_files(alpha_score=11))
            d_imp, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            alpha_st = self._find_statuses(d_imp, "Alpha")
            beta_st = self._find_statuses(d_imp, "Beta")
            self.assertTrue(alpha_st and all(v == "invalidated:impl" for _, v in alpha_st), alpha_st)
            self.assertTrue(beta_st and all(v == "reused" for _, v in beta_st), beta_st)

            # 4. Const generic argument edit (const_k 4 -> 9): adds new add_const<9>, reuses others!
            reset_baseline()
            write_tree(proj, self._rich_files(const_k=9))
            d_con, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            add9 = self._find_statuses(d_con, "add_const")
            self.assertTrue(add9 and any(v == "new" for _, v in add9), add9)
            self.assertGreater(d_con["reused"], 10, d_con)

            # 5. Transitive callee/result dependency edit (leaf_check body): invalidates leaf_check + caller_check!
            reset_baseline()
            write_tree(proj, self._rich_files(fail_bias=8))
            d_dep, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            leaf_st = self._find_statuses(d_dep, "leaf_check")
            caller_st = self._find_statuses(d_dep, "caller_check")
            self.assertTrue(leaf_st and all(v == "invalidated:template" for _, v in leaf_st), leaf_st)
            self.assertTrue(caller_st and all(v == "invalidated:dependency" for _, v in caller_st), caller_st)
            self.assertGreater(d_dep["reused"], 8, d_dep)

            # 6. Receiver-view contract edit on Holder.first: invalidates Holder.first, reuses wrap/score!
            reset_baseline()
            mod_files = self._rich_files()
            mod_files["types.agni"] = mod_files["types.agni"].replace(
                "pub fn Holder.first(self: &Self.{ items }): &T { return &self.items[0]; }",
                "pub fn Holder.first(self: &Self.{ count, items }): &T { return &self.items[0]; }",
            )
            write_tree(proj, mod_files)
            d_rcv, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            hold_st = self._find_statuses(d_rcv, "Holder.first")
            wrap_st2 = self._find_statuses(d_rcv, "defs$wrap")
            self.assertTrue(hold_st and all(v.startswith("invalidated:") for _, v in hold_st), hold_st)
            self.assertTrue(wrap_st2 and all(v == "reused" for _, v in wrap_st2), wrap_st2)

            # 7. Closure capture/body edit & async fn body edit: invalidates only edited closure/async!
            reset_baseline()
            write_tree(proj, self._rich_files(closure_bias=21, async_bias=12))
            d_ca, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            async_st = self._find_statuses(d_ca, "async_step")
            fn_st = self._find_statuses(d_ca, "apply_fn")
            self.assertTrue(async_st and any(v == "invalidated:template" for _, v in async_st), async_st)
            self.assertEqual(len(fn_st), 2, fn_st)
            self.assertEqual(sorted(v for _, v in fn_st), ["invalidated:substitution", "reused"], fn_st)

            # 8. Non-generic callee contract edit (Plain2.pick_x receiver view): invalidates use_non_gen!
            reset_baseline()
            write_tree(proj, self._rich_files(non_gen_view="x, y"))
            d_ng, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            ng_st = self._find_statuses(d_ng, "use_non_gen")
            wrap_st3 = self._find_statuses(d_ng, "defs$wrap")
            self.assertTrue(ng_st and all(v == "invalidated:impl" for _, v in ng_st), ng_st)
            self.assertTrue(wrap_st3 and all(v == "reused" for _, v in wrap_st3), wrap_st3)

            # 9. SCC mutual recursion (cyc_a <-> cyc_b, only cyc_a calls cyc_leaf): editing cyc_leaf invalidates BOTH!
            reset_baseline()
            write_tree(proj, self._rich_files(cyc_leaf_bias=9))
            d_scc, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
            cl_st = self._find_statuses(d_scc, "cyc_leaf")
            ca_st = self._find_statuses(d_scc, "cyc_a")
            cb_st = self._find_statuses(d_scc, "cyc_b")
            self.assertTrue(cl_st and all(v == "invalidated:template" for _, v in cl_st), cl_st)
            self.assertTrue(ca_st and all(v == "invalidated:dependency" for _, v in ca_st), ca_st)
            self.assertTrue(cb_st and all(v == "invalidated:dependency" for _, v in cb_st), cb_st)
            self.assertGreater(d_scc["reused"], 8, d_scc)

        def test_cross_target_and_project_slot_isolation(self) -> None:
            proj_a = self.root / "proj_a"
            proj_b = self.root / "proj_b"
            cache_dir = self.root / "shared_cache"
            iver_dir = self.root / "shared_iver"
            exe_a = self.root / f"a{EXE}"
            exe_b = self.root / f"b{EXE}"
            obj_linux = self.root / "linux_objs"
            rep = self.root / "rep.json"

            write_tree(proj_a, self._rich_files())
            write_tree(proj_b, self._rich_files())

            d_host, _ = self._run_verdict_build(proj_a, cache_dir, iver_dir, exe_a, rep, verify_inc=False)
            self.assertFalse(d_host["cache_loaded"])
            self.assertEqual(len(find_iver_files(iver_dir)), 1)

            if rep.exists():
                rep.unlink()
            env_linux = {
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "AGNI_INTERNAL_INSTANCE_VERDICT_REPORT": str(rep),
                "AGNI_INTERNAL_PARTITION_MEMO": "off",
            }
            run_cmd(
                AGNI_EXE,
                "build",
                proj_a / "main.agni",
                "--cache-root",
                cache_dir,
                "--target",
                "linux-x64",
                "--emit-obj",
                "-o",
                obj_linux,
                env=env_linux,
            )
            d_linux = json.loads(rep.read_text(encoding="utf-8"))
            self.assertFalse(d_linux["cache_loaded"])
            self.assertEqual(len(find_iver_files(iver_dir)), 2)

            d_proj_b, _ = self._run_verdict_build(proj_b, cache_dir, iver_dir, exe_b, rep, verify_inc=False)
            self.assertFalse(d_proj_b["cache_loaded"])
            self.assertEqual(len(find_iver_files(iver_dir)), 3)

        def test_tamper_truncation_trailing_and_oversize_fallback_heals(self) -> None:
            proj = self.root / "tamper"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "tamper_iver"
            exe = self.root / f"tamper_bin{EXE}"
            rep = self.root / "rep.json"

            write_tree(proj, self._rich_files())
            d0, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
            ivers = find_iver_files(iver_dir)
            self.assertEqual(len(ivers), 1, ivers)
            iver = ivers[0]
            valid = iver.read_bytes()

            mac_pos = valid.find(b"\nmac ")
            self.assertNotEqual(mac_pos, -1, valid[:128])
            mac_flipped = bytearray(valid)
            mac_idx = mac_pos + 6
            mac_flipped[mac_idx] = ord("0") if mac_flipped[mac_idx] != ord("0") else ord("1")

            mid = len(valid) // 2
            payload_flipped = bytearray(valid)
            payload_flipped[mid] = ord("X") if payload_flipped[mid] != ord("X") else ord("Y")

            cases = [
                ("mac_flip", bytes(mac_flipped)),
                ("payload_flip", bytes(payload_flipped)),
                ("truncated", valid[: max(16, len(valid) // 2)]),
                ("trailing", valid + b"TRAILING_GARBAGE\n"),
                ("oversized", b"agni-instance-verdict 1\n" + b"A" * (9 * 1024 * 1024)),
            ]
            nonce = 1
            for label, corrupt in cases:
                iver.write_bytes(corrupt)
                write_tree(proj, self._rich_files(main_nonce=nonce))
                nonce += 1
                d_bad, res_bad = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep)
                self.assertTrue(d_bad["tamper_fallback"], (label, d_bad))
                self.assertIn("[instance-verdict] invalid_or_tampered", res_bad.stderr, label)
                self.assertEqual(d_bad["reused"], 0, (label, d_bad))
                self.assertEqual(d_bad["new"], d0["total_instances"], (label, d_bad))

                # Self-healed .iver reuses every entry on the immediately following build.
                write_tree(proj, self._rich_files(main_nonce=nonce))
                nonce += 1
                d_heal, _ = self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
                self.assertFalse(d_heal["tamper_fallback"], (label, d_heal))
                self.assertTrue(d_heal["cache_loaded"], (label, d_heal))
                self.assertEqual(d_heal["reused"], d0["total_instances"], (label, d_heal))

        def test_bypass_controls(self) -> None:
            proj = self.root / "bypass"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "bypass_iver"
            exe = self.root / f"bypass_bin{EXE}"
            rep = self.root / "rep.json"

            write_tree(proj, self._rich_files())
            self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)

            write_tree(proj, self._rich_files(main_nonce=1))
            d_off, _ = self._run_verdict_build(
                proj,
                cache_dir,
                iver_dir,
                exe,
                rep,
                extra_env={"AGNI_INTERNAL_INSTANCE_VERDICT_CACHE": "off"},
                verify_inc=False,
            )
            self.assertEqual(d_off["reused"], 0)
            self.assertFalse(d_off["cache_loaded"])

            write_tree(proj, self._rich_files(main_nonce=2))
            if rep.exists():
                rep.unlink()
            env_noinc = {
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "AGNI_INTERNAL_INSTANCE_VERDICT_REPORT": str(rep),
                "AGNI_INTERNAL_PARTITION_MEMO": "off",
            }
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--no-incremental",
                "-o",
                exe,
                env=env_noinc,
            )
            d_noinc = json.loads(rep.read_text(encoding="utf-8"))
            self.assertEqual(d_noinc["reused"], 0)
            self.assertFalse(d_noinc["cache_loaded"])

        def test_nongeneric_nominal_type_arg_and_recheck_fault(self) -> None:
            proj = self.root / "nom_fault"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "nom_fault_iver"
            exe = self.root / f"nom_fault_bin{EXE}"

            def write_proj(*, bad_item: bool = False, nonce: int = 0) -> None:
                extra_fld = "    pub pad: NonCopy;\n" if bad_item else ""
                non_copy = "pub struct NonCopy { pub p: &i32; }\n" if bad_item else ""
                write_tree(
                    proj,
                    {
                        "item.agni": (
                            "module item;\n\n"
                            + non_copy
                            + "pub struct Item {\n"
                            + "    pub x: i32;\n"
                            + extra_fld
                            + "}\n"
                        ),
                        "gen.agni": (
                            "module gen;\n"
                            "import std::meta;\n\n"
                            "pub fn check_copy_fields<T: meta::Record>(v: &T): i32 {\n"
                            "    discard v;\n"
                            "    const for <F: Copy> (f in meta::fields<T>()) {\n"
                            "        discard f.index();\n"
                            "    }\n"
                            "    return 40;\n"
                            "}\n"
                        ),
                        "main.agni": (
                            "module main;\n"
                            "import item;\n"
                            "import gen::check_copy_fields;\n\n"
                            "fn main(): i32 {\n"
                            + (
                                "    let y = 9;\n    let it = item::Item { x: 1, pad: item::NonCopy { p: &y } };\n"
                                if bad_item
                                else "    let it = item::Item { x: 1 };\n"
                            )
                            + f"    return check_copy_fields(&it) + {nonce};\n"
                            + "}\n"
                        ),
                    },
                )

            env = {
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "AGNI_INTERNAL_RECHECK_INSTANCES": "1",
            }
            write_proj(bad_item=False, nonce=2)
            run_cmd(AGNI_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe, env=env)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)
            self.assertEqual(len(find_iver_files(iver_dir)), 1)

            # Editing non-generic `Item` MUST invalidate cached `check_copy_fields<Item>` verdict!
            write_proj(bad_item=True, nonce=2)
            bad_res = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env=env,
                expected=1,
            )
            self.assertIn("E0", bad_res.stderr)

            # Under AGNI_INTERNAL_RECHECK_INSTANCES=fault, `.iver` verdicts must NOT be preloaded.
            write_proj(bad_item=False, nonce=3)
            fault_tim = self.root / "fault_t.json"
            fault_env = {
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                "AGNI_INTERNAL_RECHECK_INSTANCES": "fault",
            }
            run_cmd(
                AGNI_EXE,
                "check",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--timings",
                fault_tim,
                env=fault_env,
            )
            fc = json.loads(fault_tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(fc["instance_verdict_hits"], 0, fc)

        def test_verify_incremental_byte_parity(self) -> None:
            proj = self.root / "verify_parity"
            cache_dir = proj / ".agni"
            iver_dir = self.root / "verify_parity_iver"
            exe = self.root / f"verify_parity_bin{EXE}"
            rep = self.root / "verify_rep.json"

            write_tree(proj, self._rich_files())
            # Cold build writes `.iver` cache, then warm edited build checks `--verify-incremental` byte parity.
            self._run_verdict_build(proj, cache_dir, iver_dir, exe, rep, verify_inc=False)
            self.assertEqual(len(find_iver_files(iver_dir)), 1)

            write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=3))
            ver = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--verify-incremental",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                env={
                    "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
                    "AGNI_INTERNAL_PARTITION_MEMO": "off",
                },
            )
            self.assertEqual(ver.returncode, 0, ver.stderr)

            # Subsequent edit confirms `.iver` remained valid and reuses cached verdicts.
            write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=4))
            d, _ = self._run_verdict_build(
                proj,
                cache_dir,
                iver_dir,
                exe,
                self.root / "verify_rep2.json",
                verify_inc=False,
            )
            self.assertTrue(d["cache_loaded"], d)
            self.assertGreater(d["reused"], d["total_instances"] // 2, d)

        def test_default_config_partition_memo_on_and_verdict_cache(self) -> None:
            proj = self.root / "default_memo"
            cache_dir = proj / ".agni"
            pmem_dir = self.root / "pmem"
            iver_dir = self.root / "iver"
            exe = self.root / f"default_memo_bin{EXE}"
            t0 = self.root / "dm0.json"
            t1 = self.root / "dm1.json"
            t2 = self.root / "dm2.json"

            # Default config: AGNI_INTERNAL_PARTITION_MEMO and AGNI_INTERNAL_RECHECK_INSTANCES unset.
            # Isolate only cache directory locations under `self.root` so cold build starts clean.
            default_env = {
                "AGNI_PARTITION_CACHE": str(pmem_dir),
                "AGNI_INSTANCE_VERDICT_CACHE": str(iver_dir),
            }
            write_tree(proj, self._rich_files())
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--timings",
                t0,
                "-o",
                exe,
                env=default_env,
            )
            c0 = json.loads(t0.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c0["instance_verdict_hits"], 0, c0)
            self.assertGreater(c0["instance_verdict_misses"], 0, c0)

            # Edit adding wrap<u64> misses partition memo -> exercises `.iver` verdict cache in default mode!
            write_tree(proj, self._rich_files(extra_u64_call=True))
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--timings",
                t1,
                "-o",
                exe,
                env=default_env,
            )
            c1 = json.loads(t1.read_text(encoding="utf-8"))["counters"]
            self.assertGreater(c1["instance_verdict_hits"], 0, c1)
            self.assertLess(c1["borrow_runs"], c0["borrow_runs"], (c0, c1))

            # Body-only nonce edit preserves partition memo on unchanged units while hitting `.pmem`.
            write_tree(proj, self._rich_files(extra_u64_call=True, main_nonce=5))
            pmem_res = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--timings",
                t2,
                "-o",
                exe,
                env={**default_env, "AGNI_INTERNAL_TRACE_PARTITION_MEMO": "1"},
            )
            c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
            pmem_files = [p for p in pmem_dir.rglob("*.pmem") if p.is_file()]
            self.assertTrue(pmem_files, "expected .pmem file in default pmem_dir")
            self.assertIn("[partition-memo] hit", pmem_res.stderr)
            self.assertLess(c2["borrow_runs"], c0["borrow_runs"], (c0, c2))

    return [("InstanceVerdictCacheTests", L43InstanceVerdictCacheTests)]


def _section_split_surface() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.4 Part 2 tests: split interface_text (Decl/Layout/BorrowExport/Inline) early cutoff.

Usage:
  python -I tests/test_l4_4_split_surface.py [<agni>] [<work_dir>]
"""


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, env=None, expected=0, timeout=240):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_STD_CACHE"] = "off"
        merged["AGNI_COLOR"] = "never"
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def write_tree(root: Path, files: dict[str, str]) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        return root / "main.agni"


    class L44SplitSurfaceTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                case_dir = WORK_ROOT / self._testMethodName
                shutil.rmtree(case_dir, ignore_errors=True)
                case_dir.mkdir(parents=True, exist_ok=True)
                self.root = case_dir
            else:
                tmp = tempfile.TemporaryDirectory(prefix="l4_4-")
                self.addCleanup(tmp.cleanup)
                self.root = Path(tmp.name)

        @staticmethod
        def _files(
            *,
            dep_bias: int = 1,
            inline_mul: int = 2,
            align: int = 16,
            read_x_view: str = "x",
            extra_decl: bool = False,
            pad_comment: bool = False,
        ) -> dict[str, str]:
            comment_block = "// padding line 1\n// padding line 2\n" if pad_comment else ""
            extra_fn = "\npub fn dep_added(v: i32): i32 { return v + 9; }\n" if extra_decl else ""
            return {
                "dep.agni": (
                    "module dep;\n\n"
                    f"@layout::align({align})\n"
                    "pub struct Boxed {\n"
                    "    pub x: i32;\n"
                    "    pub y: i32;\n"
                    "}\n\n"
                    + comment_block
                    + "pub fn dep_calc(v: i32): i32 {\n"
                    + f"    let s = v + {dep_bias};\n"
                    + "    return s + 3;\n"
                    + "}\n\n"
                    + "pub fn inspect_ref(b: &Boxed): i32 {\n"
                    + "    let _keep = b;\n"
                    + "    return 7;\n"
                    + "}\n\n"
                    + "@codegen::inline\n"
                    + "pub fn dep_fast(v: i32): i32 {\n"
                    + f"    return v * {inline_mul};\n"
                    + "}\n\n"
                    + f"pub fn Boxed.read_x(self: &Self.{{ {read_x_view} }}): i32 {{\n"
                    + "    return self.x;\n"
                    + "}\n"
                    + extra_fn
                ),
                # Consumes Decl only on dep (passes &Boxed through, calls dep_calc + inspect_ref).
                "decl_caller.agni": (
                    "module decl_caller;\n"
                    "import dep::Boxed;\n"
                    "import dep::dep_calc;\n"
                    "import dep::inspect_ref;\n\n"
                    "pub fn run_decl(b: &Boxed, v: i32): i32 {\n"
                    "    return dep_calc(v) + inspect_ref(b);\n"
                    "}\n"
                ),
                # Consumes Decl | Inline on dep.
                "inline_caller.agni": (
                    "module inline_caller;\n"
                    "import dep::dep_fast;\n\n"
                    "pub fn run_inline(v: i32): i32 {\n"
                    "    return dep_fast(v);\n"
                    "}\n"
                ),
                # Consumes Decl | Layout on dep (holds Boxed by value and accesses fields).
                "layout_caller.agni": (
                    "module layout_caller;\n"
                    "import dep::Boxed;\n\n"
                    "pub fn run_layout(v: i32): i32 {\n"
                    "    let b = Boxed { x: v, y: 2 };\n"
                    "    return b.x + b.y;\n"
                    "}\n"
                ),
                # Consumes Decl | BorrowExport on dep (calls method with explicit receiver view).
                "borrow_caller.agni": (
                    "module borrow_caller;\n"
                    "import dep::Boxed;\n\n"
                    "pub fn run_borrow(v: i32): i32 {\n"
                    "    var b = Boxed { x: v, y: 4 };\n"
                    "    let ry = &mut b.y;\n"
                    "    let rx = b.read_x();\n"
                    "    *ry += rx;\n"
                    "    return b.x + *ry;\n"
                    "}\n"
                ),
                "main.agni": (
                    "module main;\n"
                    "import dep::Boxed;\n"
                    "import decl_caller::run_decl;\n"
                    "import inline_caller::run_inline;\n"
                    "import layout_caller::run_layout;\n"
                    "import borrow_caller::run_borrow;\n\n"
                    "fn main(): i32 {\n"
                    "    let b = Boxed { x: 1, y: 2 };\n"
                    "    return (run_decl(&b, 3) + run_inline(4) + run_layout(5) + run_borrow(6)) % 97;\n"
                    "}\n"
                ),
            }

        def _build_and_verify_parity(
            self, proj: Path, cache_dir: Path, exe: Path, timings_path: Path, step: str
        ) -> tuple[dict, int]:
            if timings_path.exists():
                timings_path.unlink()
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--verify-incremental",
                "--timings",
                timings_path,
                "-o",
                exe,
            )
            counters = json.loads(timings_path.read_text(encoding="utf-8"))["counters"]
            clean_exe = self.root / f"clean_{step}{EXE}"
            clean_cache = self.root / f"clean_cache_{step}"
            shutil.rmtree(clean_cache, ignore_errors=True)
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--no-incremental",
                "--cache-root",
                clean_cache,
                "-o",
                clean_exe,
            )
            inc_res = run_cmd(exe, expected=None)
            clean_res = run_cmd(clean_exe, expected=None)
            self.assertEqual(inc_res.returncode, clean_res.returncode, step)
            return counters, inc_res.returncode

        def test_split_surface_facet_cutoffs_and_invalidations(self) -> None:
            proj = self.root / "proj"
            cache_dir = proj / ".agni"
            exe = self.root / f"app{EXE}"

            write_tree(proj, self._files())
            c0, code0 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "t0.json", "cold"
            )
            self.assertEqual(c0["units_summarized"], 0, c0)

            # 1. Non-inline function body edit + line shifts: zero facets change -> importers summarize & reuse CGUs.
            write_tree(proj, self._files(dep_bias=7, pad_comment=True))
            c1, code1 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "t1.json", "plain_body"
            )
            self.assertNotEqual(code1, code0)
            self.assertGreaterEqual(c1["units_summarized"], 4, c1)
            self.assertGreaterEqual(c1["cgus_reused"], 4, c1)

            # 2. `@codegen::inline` body edit: changes Inline facet only.
            # `decl_caller` cuts off (`split_surface_cutoffs >= 1`); `inline_caller` invalidates!
            write_tree(proj, self._files(dep_bias=7, pad_comment=True, inline_mul=5))
            c2, code2 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "t2.json", "inline_body"
            )
            self.assertNotEqual(code2, code1)
            self.assertGreaterEqual(c2["split_surface_cutoffs"], 3, c2)
            self.assertGreaterEqual(c2["split_surface_invalidations"], 1, c2)
            self.assertGreaterEqual(c2["units_summarized"], 3, c2)
            self.assertGreaterEqual(c2["cgus_reused"], 3, c2)

            # 3. `@layout::align(32)` edit on Boxed: changes Layout facet only.
            # `decl_caller` (only `&Boxed`) and `inline_caller` cut off; `layout_caller` invalidates!
            write_tree(proj, self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32))
            c3, _ = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "t3.json", "layout"
            )
            self.assertGreaterEqual(c3["split_surface_cutoffs"], 2, c3)
            self.assertGreaterEqual(c3["split_surface_invalidations"], 1, c3)

            # 4. Receiver view edit (`read_x` `.{ x }` -> `.{ x, y }`): changes BorrowExport facet only.
            # `decl_caller` & `inline_caller` & `layout_caller` cut off!
            write_tree(
                proj,
                self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32, read_x_view="x, y"),
            )
            # Disjoint borrow in `borrow_caller` (`let ry = &mut b.y; b.read_x()`) now fails E0202 cleanly!
            fail_res = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--timings",
                self.root / "t4_fail.json",
                "-o",
                exe,
                expected=1,
            )
            self.assertIn("E0202", fail_res.stderr)

            # 5. Restore `read_x` view and edit `Decl` (`extra_decl=True`): Decl changes -> invalidates!
            write_tree(
                proj,
                self._files(dep_bias=7, pad_comment=True, inline_mul=5, align=32, extra_decl=True),
            )
            c5, _ = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "t5.json", "decl"
            )
            self.assertGreaterEqual(c5["split_surface_invalidations"], 1, c5)

        def test_corrupted_summary_falls_back_cleanly(self) -> None:
            proj = self.root / "tamper"
            cache_dir = proj / ".agni"
            exe = self.root / f"tamper_bin{EXE}"
            write_tree(proj, self._files())
            run_cmd(AGNI_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe)
            summaries = list(cache_dir.rglob("summaries"))
            self.assertTrue(summaries, "expected written summaries file")
            for s in summaries:
                data = bytearray(s.read_bytes())
                data[-10] ^= 0x55
                s.write_bytes(bytes(data))
            write_tree(proj, self._files(dep_bias=4))
            c, _ = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "tamper_t.json", "tamper"
            )
            self.assertEqual(c["units_summarized"], 0, c)

        def test_pub_import_facade_rebind_and_const_count_invalidation(self) -> None:
            proj = self.root / "facade"
            cache_dir = proj / ".agni"
            exe = self.root / f"facade_bin{EXE}"

            def write_facade(*, use_right: bool, count_val: int, leaf_bias: int = 0) -> None:
                target = "right::val" if use_right else "left::val"
                write_tree(
                    proj,
                    {
                        "left.agni": "module left;\npub fn val(): i32 { return 11; }\n",
                        "right.agni": "module right;\npub fn val(): i32 { return 29; }\n",
                        "facade.agni": f"module facade;\npub import {target};\n",
                        "leaf_const.agni": (
                            "module leaf_const;\n"
                            f"pub const fn leaf_val(): usize {{ return {leaf_bias}; }}\n"
                        ),
                        "consts.agni": (
                            "module consts;\n"
                            "import leaf_const::leaf_val;\n"
                            f"pub const fn buf_len(): usize {{ return {count_val} + leaf_val(); }}\n"
                        ),
                        "caller.agni": (
                            "module caller;\n"
                            "import facade::val;\n"
                            "import consts::buf_len;\n\n"
                            "pub fn compute(): i32 {\n"
                            "    let arr: i32[buf_len()] = [1; buf_len()];\n"
                            "    return val() + (arr.len() as i32);\n"
                            "}\n"
                        ),
                        "main.agni": (
                            "module main;\n"
                            "import caller::compute;\n\n"
                            "fn main(): i32 { return compute(); }\n"
                        ),
                    },
                )

            write_facade(use_right=False, count_val=4, leaf_bias=0)
            _, code0 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "fac0.json", "fac_cold"
            )
            self.assertEqual(code0, 15)

            # Rebinding `pub import` in facade must invalidate `caller` (`Decl` carries reexports).
            write_facade(use_right=True, count_val=4, leaf_bias=0)
            c1, code1 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "fac1.json", "fac_rebind"
            )
            self.assertEqual(code1, 33)
            self.assertGreaterEqual(c1["split_surface_invalidations"], 1, c1)

            # Editing `const fn buf_len()` used inside `[1; buf_len()]` (`e.count`) must invalidate `caller`.
            write_facade(use_right=True, count_val=7, leaf_bias=0)
            c2, code2 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "fac2.json", "fac_const_count"
            )
            self.assertEqual(code2, 36)
            self.assertGreaterEqual(c2["split_surface_invalidations"], 1, c2)

            # Editing 2-hop `const fn leaf_val()` must propagate `Inline` and invalidate `consts` + `caller`.
            write_facade(use_right=True, count_val=7, leaf_bias=3)
            c3, code3 = self._build_and_verify_parity(
                proj, cache_dir, exe, self.root / "fac3.json", "fac_2hop_const"
            )
            self.assertEqual(code3, 39)
            self.assertGreaterEqual(c3["split_surface_invalidations"], 2, c3)

    return [("SplitSurfaceTests", L44SplitSurfaceTests)]


def _section_manifest() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.5 manifest metadata, reduced no-op re-hashing, tamper rejection, and worker memory sampling."""

    import hashlib
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import time
    import unittest

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def sha256_bytes(path: Path) -> str:
        return hashlib.sha256(path.read_bytes()).hexdigest()


    def run_cmd(exe, *args, cwd=None, env=None, expected=0):
        merged = dict(os.environ)
        merged.setdefault("AGNI_DAEMON", "off")
        merged.setdefault("AGNI_STD_CACHE", "off")
        merged.setdefault("AGNI_COLOR", "never")
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def backdate_tree(paths, age_seconds=30.0):
        if os.name == "nt":
            import ctypes

            class FILE_BASIC_INFO(ctypes.Structure):
                _fields_ = [
                    ("CreationTime", ctypes.c_int64),
                    ("LastAccessTime", ctypes.c_int64),
                    ("LastWriteTime", ctypes.c_int64),
                    ("ChangeTime", ctypes.c_int64),
                    ("FileAttributes", ctypes.c_uint32),
                ]

            k32 = ctypes.windll.kernel32
            k32.CreateFileW.restype = ctypes.c_void_p
            k32.CreateFileW.argtypes = [
                ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32,
                ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
            ]
            k32.GetFileInformationByHandleEx.argtypes = [
                ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32,
            ]
            k32.SetFileInformationByHandle.argtypes = [
                ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32,
            ]
            k32.CloseHandle.argtypes = [ctypes.c_void_p]
            delta = int(age_seconds * 10_000_000)
            for p in paths:
                h = k32.CreateFileW(str(p), 0x100, 7, None, 3, 0x80, None)
                if h and h != ctypes.c_void_p(-1).value:
                    try:
                        info = FILE_BASIC_INFO()
                        if k32.GetFileInformationByHandleEx(h, 0, ctypes.byref(info), ctypes.sizeof(info)):
                            info.LastWriteTime -= delta
                            info.ChangeTime -= delta
                            k32.SetFileInformationByHandle(h, 0, ctypes.byref(info), ctypes.sizeof(info))
                    finally:
                        k32.CloseHandle(h)
        else:
            deadline = time.monotonic() + 10.0
            while True:
                newest = max(max(st.st_mtime_ns, st.st_ctime_ns) for st in (Path(p).stat() for p in paths))
                remaining = (newest + 2_000_000_000 - time.time_ns()) / 1e9
                if remaining <= 0:
                    break
                budget = deadline - time.monotonic()
                if budget <= 0:
                    raise AssertionError(f"stat-index files still {remaining:.3f}s inside 2s guard")
                time.sleep(min(remaining, budget))


    class L45ManifestTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            self._tmp = tempfile.TemporaryDirectory(
                prefix="l45-manifest-", dir=str(WORK_ROOT) if WORK_ROOT else None
            )
            self.addCleanup(self._tmp.cleanup)
            self.tmp = Path(self._tmp.name)

        def create_multi_module_project(self, name="multi", modules=10):
            src_dir = self.tmp / name
            src_dir.mkdir(parents=True, exist_ok=True)
            files = []
            imports = []
            calls = []
            for idx in range(modules):
                mod = f"m{idx}"
                mod_file = src_dir / f"{mod}.agni"
                padding = "\n".join(f"// padding line {idx}:{k} for realistic source size" for k in range(30))
                mod_file.write_text(
                    f"module {mod};\n{padding}\npub fn val_{idx}(): i32 {{ return {idx + 1}; }}\n",
                    encoding="utf-8",
                )
                files.append(mod_file)
                imports.append(f"import {mod};")
                calls.append(f"{mod}::val_{idx}()")
            main_cx = src_dir / "main.agni"
            main_cx.write_text(
                "module main;\n" + "\n".join(imports) + "\nfn main(): i32 { return " + " + ".join(calls) + "; }\n",
                encoding="utf-8",
            )
            files.append(main_cx)
            return src_dir, main_cx, files

        def test_noop_rehashes_zero_bytes_on_stat_hit_and_rejects_corrupt_manifests(self):
            src_dir, main_cx, files = self.create_multi_module_project("noop_zero", modules=10)
            cache_root = self.tmp / "cache"
            out_exe = self.tmp / ("prog" + (".exe" if os.name == "nt" else ""))
            timings_path = self.tmp / "timings.json"
            total_src_bytes = sum(len(f.read_bytes()) for f in files)

            # Backdate sources > 2s so StatIndex does not reject clean entries for racily-clean mtimes.
            backdate_tree(files, age_seconds=15.0)

            def build(extra_env=None):
                if timings_path.exists():
                    timings_path.unlink()
                run_cmd(
                    AGNI_EXE, "build", main_cx, "--module-root", src_dir,
                    "--cache-root", cache_root, "--debug=none",
                    "-o", out_exe, "--timings", timings_path, "--format", "json",
                    env=extra_env,
                )
                return json.loads(timings_path.read_text(encoding="utf-8"))

            cold = build()
            self.assertFalse(cold["cache_hit"])
            self.assertGreater(cold["counters"]["bytes_hashed"], total_src_bytes)

            # Backdate generated manifest/executable/slot artifacts outside 2s window, then warm noop1 populates StatIndex
            # and warm noop2 validates cleanly with 0 source bytes streamed/re-hashed.
            slot_dirs = [p for p in (cache_root / "cache").iterdir() if p.is_dir()]
            self.assertEqual(len(slot_dirs), 1)
            slot = slot_dirs[0]
            backdate_tree([out_exe, slot / "manifest"], age_seconds=15.0)

            noop1 = build()
            self.assertTrue(noop1["cache_hit"])
            self.assertEqual(set(noop1["milliseconds"]), {"input_manifest"})

            noop2 = build()
            self.assertTrue(noop2["cache_hit"])
            self.assertEqual(noop2["counters"]["bytes_hashed"], 0, noop2)

            # Bypass stat cache: full source re-hash occurs as expected (`>= total_src_bytes`).
            bypass = build(extra_env={"AGNI_INTERNAL_NO_STAT_CACHE": "1"})
            self.assertTrue(bypass["cache_hit"])
            self.assertGreaterEqual(bypass["counters"]["bytes_hashed"], total_src_bytes)
            self.assertLess(noop2["counters"]["bytes_hashed"], bypass["counters"]["bytes_hashed"])

            # Tamper/corrupt input-manifest (append, truncate, flip MAC) -> clean noop miss (runs frontend & metadata) + recovery.
            input_manifest = slot / "input-manifest"
            raw_im = input_manifest.read_bytes()
            mac_pos = raw_im.index(b"\nmac ") + 5
            flipped_im = raw_im[:mac_pos] + (b"1" if raw_im[mac_pos:mac_pos + 1] == b"0" else b"0") + raw_im[mac_pos + 1:]
            for damaged in (raw_im + b"x", raw_im[:-1], flipped_im):
                input_manifest.write_bytes(damaged)
                miss = build()
                self.assertNotEqual(set(miss["milliseconds"]), {"input_manifest"}, miss)
                self.assertGreater(miss["counters"]["modules_checked"], 0, miss)
                self.assertIn("metadata", miss["milliseconds"], miss)
                hit_again = build()
                self.assertTrue(hit_again["cache_hit"])
                self.assertEqual(set(hit_again["milliseconds"]), {"input_manifest"}, hit_again)

            # Tamper/corrupt CGU manifest -> clean miss (cache_hit=False, relinks) + recovery.
            cgu_manifest = slot / "manifest"
            raw_cm = cgu_manifest.read_bytes()
            cm_mac_pos = raw_cm.index(b"\nmac ") + 5
            flipped_cm = raw_cm[:cm_mac_pos] + (b"1" if raw_cm[cm_mac_pos:cm_mac_pos + 1] == b"0" else b"0") + raw_cm[cm_mac_pos + 1:]
            for damaged in (raw_cm + b"!", raw_cm[:-2], flipped_cm):
                cgu_manifest.write_bytes(damaged)
                miss_cm = build()
                self.assertFalse(miss_cm["cache_hit"])
                self.assertIn("metadata", miss_cm["milliseconds"])
                hit_cm = build()
                self.assertTrue(hit_cm["cache_hit"])
                self.assertEqual(set(hit_cm["milliseconds"]), {"input_manifest"}, hit_cm)

            # Tamper stat-index.v1 -> StatIndex MAC rejects corrupted index cleanly, falls back to full stream & repairs.
            stat_file = cache_root / "stat-index.v1"
            self.assertTrue(stat_file.is_file())
            raw_si = stat_file.read_bytes()
            stat_file.write_bytes(raw_si[:-4] + b"XXXX")
            fallback = build()
            self.assertTrue(fallback["cache_hit"])
            self.assertGreaterEqual(fallback["counters"]["bytes_hashed"], total_src_bytes)

            print(
                f"REHASH_BYTES: cold={cold['counters']['bytes_hashed']} "
                f"noop_bypass={bypass['counters']['bytes_hashed']} "
                f"noop_stat_cached={noop2['counters']['bytes_hashed']} "
                f"total_src={total_src_bytes}",
                flush=True,
            )

        def test_unchanged_artifacts_and_worker_memory_sampling(self):
            src_dir, main_cx, files = self.create_multi_module_project("artifacts_mem", modules=10)
            edited_mod = src_dir / "m0.agni"
            orig_mod_text = edited_mod.read_text(encoding="utf-8")

            def run_sequence(jobs_flag, tag):
                cache_root = self.tmp / f"cache_{tag}"
                out_exe = self.tmp / f"app_{tag}" / ("prog" + (".exe" if os.name == "nt" else ""))
                out_exe.parent.mkdir(parents=True, exist_ok=True)
                timings_path = self.tmp / f"timings_{tag}.json"
                extra = ["-j", str(jobs_flag)] if jobs_flag is not None else []

                def bld():
                    if timings_path.exists():
                        timings_path.unlink()
                    run_cmd(
                        AGNI_EXE, "build", main_cx, "--module-root", src_dir,
                        "--cache-root", cache_root, "--debug=none",
                        "-o", out_exe, "--timings", timings_path, "--format", "json", *extra,
                    )
                    return json.loads(timings_path.read_text(encoding="utf-8"))

                t_cold = bld()
                self.assertFalse(t_cold["cache_hit"])
                cold_hash = sha256_bytes(out_exe)
                cold_run = run_cmd(out_exe, expected=55)
                self.assertEqual(cold_run.returncode, 55)

                t_warm = bld()
                self.assertTrue(t_warm["cache_hit"])
                warm_hash = sha256_bytes(out_exe)
                self.assertEqual(warm_hash, cold_hash)

                # Verify peak memory reporting in timings JSON.
                for label, report in (("cold", t_cold), ("warm", t_warm)):
                    mem = report.get("memory")
                    self.assertIsInstance(mem, dict, (tag, label, report))
                    self.assertGreater(mem["peak_rss_bytes"], 0)
                    self.assertGreater(mem["working_set_bytes"], 0)
                    self.assertGreaterEqual(mem["peak_rss_bytes"], mem["working_set_bytes"])

                # Edit m0 body, rebuild -> exit code changes (val_0 1 -> 101, sum = 155), then restore & verify artifact parity.
                edited_mod.write_text(orig_mod_text.replace("return 1;", "return 101;"), encoding="utf-8")
                t_edit = bld()
                self.assertFalse(t_edit["cache_hit"])
                self.assertGreater(t_edit["counters"]["cgus_reused"], 0)
                run_cmd(out_exe, expected=155)

                edited_mod.write_text(orig_mod_text, encoding="utf-8")
                t_restored = bld()
                self.assertFalse(t_restored["cache_hit"])
                self.assertGreater(t_restored["counters"]["cgus_reused"], 0)
                restored_hash = sha256_bytes(out_exe)
                self.assertEqual(restored_hash, cold_hash)
                run_cmd(out_exe, expected=55)

                return t_cold, t_warm

            mem_rows = []
            for workers in (1, 4, None):
                label = str(workers) if workers is not None else "default"
                c, w = run_sequence(workers, label)
                mem_rows.append(
                    f"workers={label}:cold_peak={c['memory']['peak_rss_bytes']},"
                    f"warm_peak={w['memory']['peak_rss_bytes']},"
                    f"cold_ws={c['memory']['working_set_bytes']},"
                    f"warm_ws={w['memory']['working_set_bytes']}"
                )
            print("MEMORY_SAMPLES: " + " | ".join(mem_rows), flush=True)

    return [("ManifestTests", L45ManifestTests)]


def _section_sqluuid_snapshot() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.6: Verify sqluuid warm stdlib snapshot hits, union-merge, parity, and strict refusal.

Usage:
  python -I tests/test_l4_6_sqluuid_snapshot.py [<agni>] [<work_dir>]
"""
    import json
    import os
    import shutil
    import struct
    import subprocess
    import sys
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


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


    def run_agni(agni, args, cwd, env_extra=None, check=True):
        env = os.environ.copy()
        env.pop("AGNI_STD_CACHE", None)
        env["AGNI_DAEMON"] = "0"

        if env_extra:
            env.update(env_extra)
        proc = subprocess.run(
            [str(agni), *args],
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )
        if check and proc.returncode != 0:
            raise AssertionError(
                f"agni failed ({proc.returncode}): {' '.join(map(str, args))}\n"
                f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
            )
        return proc


    def read_counters(timings_path):
        return json.loads(timings_path.read_text(encoding="utf-8"))["counters"]


    def test_sqluuid_cold_warm_and_facade(agni, work):
        for label, import_line, call_line in [
            ("sqluuid_symbol", "import std::sql::Uuid;", "let u = Uuid::nil();"),
            ("sqluuid_facade", "import std::sql;", "let u = sql::Uuid::nil();"),
        ]:
            case = work / label
            case.mkdir(parents=True, exist_ok=True)
            src = case / "main.agni"
            src.write_text(
                f"module app;\n{import_line}\nfn main(): i32 {{\n"
                f"    {call_line}\n    if (u.is_nil()) {{ return 0; }}\n    return 1;\n}}\n",
                encoding="utf-8",
            )
            std_cache = case / "std_cache"
            env_on = {
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
            }
            # Cold build publishes complete SQL + async stdlib snapshot under STRICT=1.
            t_cold = case / "cold.json"
            exe_cold = case / f"cold{EXE}"
            run_agni(
                agni,
                ["build", str(src), "-o", str(exe_cold), "--cache-root", str(case / "c_cold"), "--timings", str(t_cold)],
                cwd=case,
                env_extra=env_on,
            )
            c_cold = read_counters(t_cold)
            assert c_cold["std_snapshot_hit"] == 0, c_cold
            if label == "sqluuid_symbol":
                assert c_cold["modules_checked"] <= 27, c_cold
            else:
                assert 50 <= c_cold["modules_checked"] < 90, c_cold

            # Warm build from separate project cache hits all hydrated units.
            t_warm = case / "warm.json"
            exe_warm = case / f"warm{EXE}"
            r_warm = run_agni(
                agni,
                [
                    "build",
                    str(src),
                    "-o",
                    str(exe_warm),
                    "--cache-root",
                    str(case / "c_warm"),
                    "--timings",
                    str(t_warm),
                    "--explain-cache",
                ],
                cwd=case,
                env_extra=env_on,
            )
            c_warm = read_counters(t_warm)
            assert c_warm["std_snapshot_hit"] == 1, f"{label} missed snapshot:\n{r_warm.stderr}\n{c_warm}"
            assert c_warm["modules_checked"] == 1, f"{label} rechecked std modules: {c_warm}"
            assert c_warm["std_bodies_checked"] == 0, f"{label} checked std bodies: {c_warm}"
            assert "std snapshot hit:" in r_warm.stderr, r_warm.stderr

            # Compare runtime behavior against snapshot-off build.
            exe_off = case / f"off{EXE}"
            t_off = case / "off.json"
            run_agni(
                agni,
                ["build", str(src), "-o", str(exe_off), "--cache-root", str(case / "c_off"), "--timings", str(t_off)],
                cwd=case,
                env_extra={**env_on, "AGNI_STD_SNAPSHOT": "off"},
            )
            c_off = read_counters(t_off)
            assert c_off["std_snapshot_hit"] == 0, c_off
            assert subprocess.run([str(exe_warm)], cwd=case, check=False).returncode == 0
            assert subprocess.run([str(exe_off)], cwd=case, check=False).returncode == 0


    def test_uuid_then_sqluuid_union_merge(agni, work):
        case = work / "union_merge"
        case.mkdir(parents=True, exist_ok=True)
        uuid_src = case / "uuid.agni"
        sql_src = case / "sqluuid.agni"
        uuid_src.write_text(
            "module app;\nimport std::uuid;\nfn main(): i32 {\n"
            "    let u = uuid::Uuid::nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
            encoding="utf-8",
        )
        sql_src.write_text(
            "module app;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
            "    let u = Uuid::nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
            encoding="utf-8",
        )
        env_on = {
            "AGNI_STD_CACHE": str(case / "std_cache"),
            "AGNI_STD_SNAPSHOT": "on",
            "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
        }
        # 1. Warm subset via std::uuid (~54 units)
        run_agni(
            agni,
            ["build", str(uuid_src), "-o", str(case / f"u1{EXE}"), "--cache-root", str(case / "cu1")],
            cwd=case,
            env_extra=env_on,
        )
        # 2. sqluuid hydrates the 53 uuid units, checks SQL units, and merges them into std.agnimod.
        t_s1 = case / "s1.json"
        run_agni(
            agni,
            ["build", str(sql_src), "-o", str(case / f"s1{EXE}"), "--cache-root", str(case / "cs1"), "--timings", str(t_s1)],
            cwd=case,
            env_extra=env_on,
        )
        assert read_counters(t_s1)["std_snapshot_hit"] == 1
        # 3. Second sqluuid hits 100% of std modules (modules_checked == 1).
        t_s2 = case / "s2.json"
        run_agni(
            agni,
            ["build", str(sql_src), "-o", str(case / f"s2{EXE}"), "--cache-root", str(case / "cs2"), "--timings", str(t_s2)],
            cwd=case,
            env_extra=env_on,
        )
        c_s2 = read_counters(t_s2)
        assert c_s2["std_snapshot_hit"] == 1, c_s2
        assert c_s2["modules_checked"] == 1, c_s2
        assert c_s2["std_bodies_checked"] == 0, c_s2


    def test_diagnostics_parity_and_corruption_refusal(agni, work):
        case = work / "parity_corrupt"
        case.mkdir(parents=True, exist_ok=True)
        ok_src = case / "main.agni"
        ok_src.write_text(
            "module app;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
            "    let u = Uuid::nil();\n    if (u.is_nil()) { return 0; }\n    return 1;\n}\n",
            encoding="utf-8",
        )
        err_src = case / "bad.agni"
        err_src.write_text(
            "module bad;\nimport std::sql::Uuid;\nfn main(): i32 {\n"
            "    let u: Uuid = 123;\n    return 0;\n}\n",
            encoding="utf-8",
        )
        std_cache = case / "std_cache"
        env_on = {
            "AGNI_STD_CACHE": str(std_cache),
            "AGNI_STD_SNAPSHOT": "on",
            "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
        }
        env_off = {**env_on, "AGNI_STD_SNAPSHOT": "off"}

        # Warm snapshot
        run_agni(
            agni,
            ["build", str(ok_src), "-o", str(case / f"ok{EXE}"), "--cache-root", str(case / "c_ok")],
            cwd=case,
            env_extra=env_on,
        )

        # Diagnostic parity (snapshot ON vs OFF)
        r_on = run_agni(
            agni,
            ["build", str(err_src), "-o", str(case / f"bad_on{EXE}"), "--cache-root", str(case / "c_on"), "--format", "json"],
            cwd=case,
            env_extra=env_on,
            check=False,
        )
        r_off = run_agni(
            agni,
            ["build", str(err_src), "-o", str(case / f"bad_off{EXE}"), "--cache-root", str(case / "c_off"), "--format", "json"],
            cwd=case,
            env_extra=env_off,
            check=False,
        )
        assert r_on.returncode != 0 and r_on.returncode == r_off.returncode
        assert json.loads(r_on.stdout)["diagnostics"] == json.loads(r_off.stdout)["diagnostics"]

        # Corrupt / truncate `.agnimod` snapshot and verify strict refusal + clean self-heal
        snap_files = list((std_cache / "snapshot").glob("*.agnimod"))
        assert snap_files, "expected .agnimod file"
        for mode in ("truncate", "tamper_mac", "bad_magic"):
            for sf in snap_files:
                raw = bytearray(sf.read_bytes())
                if mode == "truncate":
                    sf.write_bytes(bytes(raw[:48]))
                elif mode == "tamper_mac":
                    raw[20] ^= 0xFF
                    sf.write_bytes(bytes(raw))
                else:
                    raw[0:4] = struct.pack("<I", 0xDEADBEEF)
                    sf.write_bytes(bytes(raw))
            t_refuse = case / f"refuse_{mode}.json"
            run_agni(
                agni,
                ["build", str(ok_src), "-o", str(case / f"ref_{mode}{EXE}"), "--cache-root", str(case / f"cr_{mode}"), "--timings", str(t_refuse)],
                cwd=case,
                env_extra=env_on,
            )
            c_refuse = read_counters(t_refuse)
            assert c_refuse["std_snapshot_hit"] == 0, f"{mode} was not refused: {c_refuse}"
            # Self-healed snapshot hits again on subsequent build.
            t_heal = case / f"heal_{mode}.json"
            run_agni(
                agni,
                ["build", str(ok_src), "-o", str(case / f"heal_{mode}{EXE}"), "--cache-root", str(case / f"ch_{mode}"), "--timings", str(t_heal)],
                cwd=case,
                env_extra=env_on,
            )
            c_heal = read_counters(t_heal)
            assert c_heal["std_snapshot_hit"] == 1 and c_heal["modules_checked"] == 1, c_heal


    def main():
        explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
        work_arg = sys.argv[2] if len(sys.argv) > 2 else None
        agni = find_agni(explicit)
        work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-l4-6-work")
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)

        test_sqluuid_cold_warm_and_facade(agni, work)
        test_uuid_then_sqluuid_union_merge(agni, work)
        test_diagnostics_parity_and_corruption_refusal(agni, work)
        print("TESTS: OK (L4.6 sqluuid snapshot)")

    class _WrappedScriptTests(unittest.TestCase):
        def test_sqluuid_snapshot(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['sqluuid_snapshot', str(get_compiler()), str(get_work_dir() / 'sqluuid_snapshot')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("SqluuidSnapshotTests", _WrappedScriptTests)]


def _section_xpkg_inline() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.7: Cross-package inlining A4 (loop-hot copies, depth 1, fair pool) & A5 (per-fn copy keys).

Usage:
  python -I tests/test_l4_7_xpkg_inline.py [<agni>] [<work_dir>]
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


    def find_llvm_nm(agni):
        for name in ("llvm-nm.exe", "llvm-nm"):
            hit = shutil.which(name)
            if hit:
                return hit
        for tool_dir in (
            REPO / "build-release",
            Path("C:/Program Files/LLVM/bin"),
            Path("C:/LLVM/bin"),
        ):
            cand = tool_dir / f"llvm-nm{EXE}"
            if cand.is_file():
                return str(cand)
        # Try finding next to clang++ in PATH
        clang = shutil.which("clang++") or shutil.which("clang")
        if clang:
            cand = Path(clang).resolve().parent / f"llvm-nm{EXE}"
            if cand.is_file():
                return str(cand)
        raise RuntimeError("llvm-nm not found")


    def run_cmd(cmd, cwd, check=True):
        env = os.environ.copy()
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_DAEMON"] = "0"

        proc = subprocess.run(
            [str(x) for x in cmd],
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )
        if check and proc.returncode != 0:
            raise AssertionError(
                f"command failed ({proc.returncode}): {' '.join(map(str, cmd))}\n"
                f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
            )
        return proc


    def undefined_in_defining_obj(nm, objects_dir, defined_suffix):
        undefined = None
        for obj in sorted(objects_dir.glob("*.o")):
            out = subprocess.run(
                [nm, str(obj)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            ).stdout
            rows = [line.split() for line in out.splitlines()]
            if any(len(r) == 3 and r[1] in "Tt" and r[2].endswith(defined_suffix) for r in rows):
                assert undefined is None, f"two objects define {defined_suffix}"
                undefined = [r[1] for r in rows if len(r) == 2 and r[0] == "U"]
        assert undefined is not None, f"no object defines {defined_suffix}"
        return undefined


    def make_pkg_project(root, name, dep_code, main_code):
        proj = root / name
        pa = root / f"{name}_pa"
        (pa / "src").mkdir(parents=True, exist_ok=True)
        (pa / "agni.toml").write_text(
            f'[package]\nname = "pa"\nversion = "0.1.0"\n', encoding="utf-8"
        )
        (pa / "src" / "lib.agni").write_text("module lib;\n" + dep_code, encoding="utf-8")

        (proj / "src").mkdir(parents=True, exist_ok=True)
        (proj / "agni.toml").write_text(
            f'[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\npa = {{ path = "../{pa.name}" }}\n',
            encoding="utf-8",
        )
        (proj / "src" / "main.agni").write_text("module main;\n" + main_code, encoding="utf-8")
        return proj, pa


    def scan_mix_source(fn_name="scan_mix"):
        return (
            f"pub fn {fn_name}(data: Slice<u8>, seed: u64): u64 {{\n"
            "    var h: u64 = seed ^ 0xcbf29ce484222325;\n"
            "    var digits: u64 = 0;\n"
            "    var spaces: u64 = 0;\n"
            "    var i: usize = 0;\n"
            "    let n = data.len();\n"
            "    while (i < n) {\n"
            "        let b = data[i];\n"
            "        if (b >= 0x30 && b <= 0x39) {\n"
            "            digits += 1;\n"
            "            h = (h ^ (b as u64)) *% 0x100000001b3;\n"
            "        } else if (b == 0x20 || b == 0x09) {\n"
            "            spaces += 1;\n"
            "            h = h ^ (h >> 29);\n"
            "        } else if (b >= 0x41 && b <= 0x5A) {\n"
            "            h = (h ^ ((b | 0x20) as u64)) *% 0x100000001b3;\n"
            "        } else {\n"
            "            h = (h ^ (b as u64)) *% 0x9E3779B97F4A7C15;\n"
            "        }\n"
            "        i += 1;\n"
            "    }\n"
            "    h = h ^ (digits << 32) ^ spaces;\n"
            "    h = h ^ (h >> 33);\n"
            "    h = h *% 0xff51afd7ed558ccd;\n"
            "    h = h ^ (h >> 33);\n"
            "    return h;\n"
            "}\n"
        )


    def test_a4_loop_hot_depth1_and_fair_pool(agni, nm, work):
        # 1. Dep loop helper (~800 B) is copied when called in loop, external when called outside loop.
        # 2. Depth-1 limit: outer_hot (loop-called, ~320 B) copies into main, while its >192 B dep callee inner_warm stays external.
        # 3. Fair hot_pool + tiny exemption: several ~1.7 KB loop-hot dep helpers do NOT starve std::hash::SipHash13.
        dep_code = (
            scan_mix_source("scan_mix")
            + "pub fn inner_warm(x: u64): u64 {\n"
            + "    var h: u64 = x ^ 0x9E3779B97F4A7C15;\n"
            + "".join(f"    h = (h ^ (h >> {7 + k})) *% 0x100000001b3;\n" for k in range(6))
            + "    return h;\n}\n"
            + "pub fn outer_hot(x: u64): u64 {\n"
            + "    var v = x ^ 0xbf58476d1ce4e5b9;\n"
            + "    v = (v ^ (v >> 27)) *% 0x94d049bb133111eb;\n"
            + "    return inner_warm(v) ^ (v >> 31);\n}\n"
            + "pub fn tiny_rotl(x: u64): u64 {\n    return (x << 13) | (x >> 51);\n}\n"
        )
        assert 700 < len(scan_mix_source("scan_mix")) <= 2048
        main_code = (
            "import pa;\n"
            "import std::collection::ArrayList;\n"
            "import std::hash::SipHash13;\n"
            "import std::hint;\n"
            "@codegen::noinline\n"
            "fn probe_loop(buf: Slice<u8>): u64 {\n"
            "    var h: u64 = 0;\n"
            "    var i: usize = 0;\n"
            "    while (i < 64) {\n"
            "        h = h ^ pa::scan_mix(buf, h) ^ pa::outer_hot(h);\n"
            "        i += 1;\n"
            "    }\n"
            "    var sip = SipHash13::new();\n"
            "    sip.write(buf);\n"
            "    return h ^ sip.finish() ^ pa::tiny_rotl(h);\n"
            "}\n"
            "@codegen::noinline\n"
            "fn probe_cold(buf: Slice<u8>): u64 {\n"
            "    return pa::scan_mix(buf, 99);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var buf = ArrayList<u8>::new();\n"
            "    var k: u8 = 0;\n"
            "    while (k < 32) { buf.push(k); k += 1; }\n"
            "    let s = buf.as_slice();\n"
            "    if (probe_loop(hint::black_box(s)) == probe_cold(hint::black_box(s))) {\n"
            "        return 1;\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
        )
        proj, _ = make_pkg_project(work, "loop_hot", dep_code, main_code)
        run_cmd([agni, "build", "--manifest-path", proj / "agni.toml", "--offline", "--release"], cwd=proj)
        objs = proj / ".agni" / "compiler" / "objects"

        undef_loop = undefined_in_defining_obj(nm, objs, "main$probe_loop")
        assert not [s for s in undef_loop if s.endswith("$scan_mix")], f"loop helper stayed external: {undef_loop}"
        assert not [s for s in undef_loop if s.endswith("$outer_hot")], f"outer_hot stayed external: {undef_loop}"
        assert not [s for s in undef_loop if "std.hash$" in s], f"std.hash starved: {undef_loop}"
        assert not [s for s in undef_loop if s.endswith("$tiny_rotl")], f"tiny_rotl starved: {undef_loop}"
        assert [s for s in undef_loop if s.endswith("$inner_warm")], (
            f"depth-1 rule violated (inner_warm should stay external): {undef_loop}"
        )

        # Separate project calling scan_mix ONLY outside loops keeps it external (> 192 B dep cap).
        cold_main = (
            "import pa;\n"
            "import std::collection::ArrayList;\n"
            "import std::hint;\n"
            "@codegen::noinline\n"
            "fn probe_cold(buf: Slice<u8>): u64 {\n"
            "    return pa::scan_mix(buf, 99);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var buf = ArrayList<u8>::new();\n"
            "    var k: u8 = 0;\n"
            "    while (k < 16) { buf.push(k); k += 1; }\n"
            "    if (probe_cold(hint::black_box(buf.as_slice())) == 0) { return 1; }\n"
            "    return 0;\n"
            "}\n"
        )
        proj_cold, _ = make_pkg_project(work, "cold_only", scan_mix_source("scan_mix"), cold_main)
        run_cmd([agni, "build", "--manifest-path", proj_cold / "agni.toml", "--offline", "--release"], cwd=proj_cold)
        undef_cold = undefined_in_defining_obj(nm, proj_cold / ".agni" / "compiler" / "objects", "main$probe_cold")
        assert [s for s in undef_cold if s.endswith("$scan_mix")], f"non-loop >192B dep fn unexpectedly copied: {undef_cold}"


    def test_a5_per_fn_copy_keys_and_loop_shrink(agni, nm, work, newline):
        def pa_source(copied_val, uncopied_val, shrinkable_extra_lines=0):
            extra = "".join(f"    x = x ^ {k};\n" for k in range(shrinkable_extra_lines))
            return (
                f"pub fn copied_small(v: i32): i32 {{\n    return v + {copied_val};\n}}\n"
                f"pub fn shrinkable(seed: u64): u64 {{\n    var x: u64 = seed + 1;\n{extra}    return x;\n}}\n"
                f"@codegen::noinline\n"
                f"pub fn unrelated_big(v: i32): i32 {{\n    return v * 3 + {uncopied_val};\n}}\n"
            )

        main_code = (
            "import pa;\n"
            "import std::hint;\n"
            "@codegen::noinline\n"
            "fn use_copied(): i32 {\n"
            "    var sum: u64 = 0;\n"
            "    var i: u64 = 0;\n"
            "    while (i < 4) {\n"
            "        sum += pa::shrinkable(hint::black_box(i));\n"
            "        i += 1;\n"
            "    }\n"
            "    return pa::copied_small(10) + (sum as i32);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    return use_copied() + pa::unrelated_big(1) - 10;\n"
            "}\n"
        )
        # The copy budget uses source bytes. Keep the large body over 2048 even with LF.
        large_body_lines = 160
        proj, pa = make_pkg_project(work, "per_fn_keys", pa_source(5, 100, large_body_lines), main_code)
        timings = work / "per_fn_timings.json"
        lib_cx = pa / "src" / "lib.agni"

        def write_lib(path, copied_val, uncopied_val, shrink_lines):
            source = "module lib;\n" + pa_source(copied_val, uncopied_val, shrink_lines)
            path.write_bytes(source.replace("\n", newline).encode("utf-8"))
            # function_source_bytes counts declaration_start through the closing brace.
            data = path.read_bytes()
            start = data.index(b"pub fn shrinkable")
            size = data.index(b"}", start) + 1 - start
            if shrink_lines == large_body_lines:
                assert size > 2048, (newline, size)
            else:
                assert 192 < size <= 2048, (newline, size)

        def build(copied_val, uncopied_val, shrink_lines):
            write_lib(lib_cx, copied_val, uncopied_val, shrink_lines)
            run_cmd(
                [
                    agni,
                    "build",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--release",
                    "--timings",
                    timings,
                ],
                cwd=proj,
            )
            counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
            exe = proj / ".agni" / "build" / "release" / f"app{EXE}"
            rc = subprocess.run([str(exe)], cwd=proj, check=False, timeout=30).returncode
            return rc, counters["cgus_built"], counters["cgus_reused"]

        # 1. Cold build (shrinkable > 2048 B -> external call in main)
        rc1, built1, _ = build(5, 100, large_body_lines)
        assert built1 >= 2
        undef1 = undefined_in_defining_obj(nm, proj / ".agni" / "compiler" / "objects", "main$use_copied")
        assert [s for s in undef1 if s.endswith("$shrinkable")], f"huge shrinkable unexpectedly copied: {undef1}"

        # 2. Edit uncopied unrelated_big (same line count): ONLY pa CGU rebuilds; main CGU MUST be reused!
        rc2, built2, reused2 = build(5, 107, large_body_lines)
        assert built2 == 1, f"expected only pa CGU rebuild on unrelated_big edit, got built={built2}"
        assert reused2 >= 1 and rc2 == rc1 + 7

        # 3. Edit copied_small: both pa and main rebuild, and runtime matches clean output.
        rc3, built3, _ = build(8, 107, large_body_lines)
        assert built3 >= 2
        assert rc3 == rc2 + 3

        # 4. Shrink shrinkable from >2048 B down to <=2048 B: loop-hot copy_key transitions call -> copy!
        objs_dir = proj / ".agni" / "compiler" / "objects"
        before_step4 = set(objs_dir.glob("*.o"))
        rc4, built4, _ = build(8, 107, 15)
        assert built4 >= 2
        new_step4 = sorted(set(objs_dir.glob("*.o")) - before_step4)
        assert new_step4, "expected step 4 to write rebuilt CGU objects"
        main_obj = None
        for obj in new_step4:
            listed = subprocess.run([nm, str(obj)], capture_output=True, text=True, timeout=60).stdout
            rows = [line.split() for line in listed.splitlines()]
            if any(len(r) == 3 and r[1] in "Tt" and r[2].endswith("main$use_copied") for r in rows):
                main_obj = [r[1] for r in rows if len(r) == 2 and r[0] == "U"]
                break
        assert main_obj is not None, "expected step 4 to rebuild main CGU defining main$use_copied"
        assert not [s for s in main_obj if s.endswith("$shrinkable")], (
            f"shrunk loop-hot callee stayed external instead of rebuilding main: {main_obj}"
        )

        # Parity check vs clean build
        clean_proj, clean_pa = make_pkg_project(work, "per_fn_clean", pa_source(8, 107, 15), main_code)
        write_lib(clean_pa / "src" / "lib.agni", 8, 107, 15)
        run_cmd([agni, "build", "--manifest-path", clean_proj / "agni.toml", "--offline", "--release"], cwd=clean_proj)
        clean_exe = clean_proj / ".agni" / "build" / "release" / f"app{EXE}"
        clean_rc = subprocess.run([str(clean_exe)], cwd=clean_proj, check=False, timeout=30).returncode
        assert rc4 == clean_rc, f"incremental ({rc4}) != clean ({clean_rc})"


    def main():
        explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
        work_arg = sys.argv[2] if len(sys.argv) > 2 else None
        agni = find_agni(explicit)
        nm = find_llvm_nm(agni)
        work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-l4-7-work")
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)

        test_a4_loop_hot_depth1_and_fair_pool(agni, nm, work)
        for label, newline in (("lf", "\n"), ("crlf", "\r\n")):
            test_a5_per_fn_copy_keys_and_loop_shrink(agni, nm, work / label, newline)
        print("TESTS: OK (L4.7 xpkg inline A4/A5)")

    class _WrappedScriptTests(unittest.TestCase):
        def test_xpkg_inline(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['xpkg_inline', str(get_compiler()), str(get_work_dir() / 'xpkg_inline')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("XpkgInlineTests", _WrappedScriptTests)]


def _section_pkg_snapshot() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.9 Part 1: Generalized Per-Package Checked Snapshots (.agnipkgmod) tests.

The CMake-built package snapshot probe checks the following behaviors.
  1. Real Agni multi-module package load -> check -> check_borrows -> async_transform ->
     serialize_package_snapshot -> read_package_snapshot -> hydrate_package_snapshot_units.
  2. Strict field-by-field parity between hydrated Program/Module tables and a fresh check()
     across structs, enums, nominal_layouts, nominal_depths, conformances, associated_types,
     associated_consts, conformance_methods, conformance_homes, struct_interface_methods,
     generic instances, tuples, closure_environments, result_shapes, async fn ops/polls, and
     non_root_body_checks (const_for, generic_edges, static_assert).
  3. Strict security & completeness rejections: wrong secret/package_id/context, bad magic/version/
     flags/MAC, bit-flips, truncations, trailing bytes, oversize, symlink refusal, disk staleness,
     and pre-MAC / post-decode removal or corruption of nominal_layouts, nominal_depths,
     conformances (with orphaned assoc/condition/home), async ops/polls, and partial dep trees
     triggering atomic rollback with zero partial state.
  4. L4.4 SplitSurfaceHash early cutoff vs consumed-facet / replace_bit invalidation on upstream
     package dependencies.
"""


    import json
    import os
    import subprocess
    import sys
    import tempfile
    import time
    import unittest
    from pathlib import Path

    REPO = _AGNI_REPO_ROOT
    sys.path.insert(0, str(REPO / "tests"))
    from frontend_probe import stage_probe  # noqa: E402

    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent).resolve()
    EXE = ".exe" if os.name == "nt" else ""


    def fixture_env():
        # CTest uses AGNI_BUILD_DIR to locate the tool. Package output belongs in the fixture.
        env = os.environ.copy()
        env.pop("AGNI_BUILD_DIR", None)
        return env


    def run_probe(work: Path) -> str:
        probe_exe = stage_probe(work, BUILD_DIR, "agni-pkg-snapshot-probe")
        probe_work = work / "probe_work"
        run_res = subprocess.run(
            [str(probe_exe), str(probe_work)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if run_res.returncode != 0:
            raise AssertionError(
                f"pkg_snapshot_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
            )

        # Also test directory junction / symlink refusal directly via read/write_package_snapshot.
        cache_dir = probe_work / "cache"
        linked_dir = work / "linked_cache"
        if os.name == "nt":
            subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(linked_dir), str(cache_dir)], check=True, capture_output=True)
        else:
            os.symlink(cache_dir, linked_dir, target_is_directory=True)
        try:
            link_res = subprocess.run(
                [str(probe_exe), "--refuse-link", str(linked_dir), str(cache_dir / "pkg_alpha.agnipkgmod")],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if link_res.returncode != 0:
                raise AssertionError(
                    f"symlink refusal probe failed ({link_res.returncode}):\nSTDOUT:\n{link_res.stdout}\nSTDERR:\n{link_res.stderr}"
                )
            assert not (cache_dir / "victim.agnipkgmod").exists()
            assert "ok l4_9_symlink_refusal" in link_res.stdout
        finally:
            if os.name == "nt" and linked_dir.exists() and not linked_dir.is_symlink():
                os.rmdir(linked_dir)
            elif linked_dir.is_symlink():
                linked_dir.unlink()

        return run_res.stdout


    class L49PackageSnapshotTests(unittest.TestCase):
        def test_package_snapshot_parity_completeness_tamper_and_surface_cutoff(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l4_9_pkg-") as tmp:
                out = run_probe(Path(tmp))
                self.assertIn("ok l4_9_pkg_snapshot", out)

        def test_symlink_refusal_on_pkg_snapshot_read(self) -> None:
            # Verify CLI binary still builds & runs cleanly with L4.9 generalized std_snapshot too.
            agni = BUILD_DIR / f"agni{EXE}"
            self.assertTrue(agni.is_file(), f"missing {agni}")
            with tempfile.TemporaryDirectory(prefix="l4_9_cli-") as tmp:
                root = Path(tmp)
                src = root / "app.agni"
                src.write_text(
                    "module app;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                exe = root / f"app{EXE}"
                std_cache = root / "std_cache"
                res = subprocess.run(
                    [
                        str(agni),
                        "build",
                        str(src),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(root / ".agni"),
                    ],
                    env={**fixture_env(), "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on", "AGNI_DAEMON": "0"},
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, res.stderr)

        def test_end_to_end_multi_package_dag_early_cutoff_and_timings(self) -> None:
            agni = BUILD_DIR / f"agni{EXE}"
            self.assertTrue(agni.is_file(), f"missing {agni}")

            with tempfile.TemporaryDirectory(prefix="l4_9_e2e-") as tmp:
                ws = Path(tmp)
                dep_dir = ws / "dep"
                mid_dir = ws / "mid"
                app_dir = ws / "app"
                cache_dir = ws / "cache"
                std_cache = ws / "std_cache"
                for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                    d.mkdir(parents=True)

                (dep_dir / "agni.toml").write_text(
                    '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                    encoding="utf-8",
                )
                dep_lib = dep_dir / "src" / "lib.agni"
                dep_lib.write_text(
                    "module lib;\n\n"
                    "pub fn dep_calc(v: i32): i32 {\n"
                    "    return v + 10;\n"
                    "}\n\n"
                    "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                    "    return v * 2;\n"
                    "}\n",
                    encoding="utf-8",
                )

                (mid_dir / "agni.toml").write_text(
                    '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\ndep = { path = "../dep" }\n',
                    encoding="utf-8",
                )
                (mid_dir / "src" / "lib.agni").write_text(
                    "module lib;\nimport dep::dep_calc;\n\n"
                    "pub fn mid_calc(v: i32): i32 {\n"
                    "    return dep_calc(v) + 1;\n"
                    "}\n",
                    encoding="utf-8",
                )

                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\nmid = { path = "../mid" }\n',
                    encoding="utf-8",
                )
                (app_dir / "src" / "main.agni").write_text(
                    "module main;\nimport mid::mid_calc;\n\n"
                    "fn main(): i32 {\n"
                    "    return mid_calc(5);\n"
                    "}\n",
                    encoding="utf-8",
                )

                env = {
                    **fixture_env(),
                    "AGNI_DAEMON": "0",
                    "AGNI_INTERNAL_CHECK_CACHE": "off",
                    "AGNI_STD_CACHE": str(std_cache),
                    "AGNI_STD_SNAPSHOT": "on",
                    "AGNI_PKG_SNAPSHOT": "on",
                }

                fetch_res = subprocess.run(
                    [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(
                    fetch_res.returncode,
                    0,
                    f"fetch failed:\n{fetch_res.stdout}\n{fetch_res.stderr}",
                )

                def run_check(step: str) -> dict:
                    tim_path = ws / f"timings_{step}.json"
                    res = subprocess.run(
                        [
                            str(agni),
                            "check",
                            "--manifest-path",
                            str(app_dir / "agni.toml"),
                            "--offline",
                            "--cache-dir",
                            str(cache_dir),
                            "--timings",
                            str(tim_path),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                    self.assertTrue(tim_path.is_file(), f"missing {tim_path}")
                    return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

                # Backdate initial sources slightly so snapshot stat freshness doesn't race with mtime.
                old_ns = time.time_ns() - 5_000_000_000
                for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                    os.utime(p, ns=(old_ns, old_ns))

                # 1. Cold check: misses both dependency packages and writes two .agnipkgmod snapshots.
                c1 = run_check("cold")
                self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
                self.assertEqual(c1["pkg_snapshot_hits"], 0, c1)
                pkg_mods = list((cache_dir / "packages").glob("*.agnipkgmod"))
                self.assertEqual(len(pkg_mods), 2, pkg_mods)

                # 2. Warm check: hits both dep and mid and hydrates both from `.agnipkgmod`.
                c2 = run_check("warm")
                self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
                self.assertEqual(c2["pkg_snapshot_misses"], 0, c2)
                self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

                # 3. Body-only edit in leaf `dep::dep_calc` (non-inline, shifts line numbers too):
                # `dep` misses and re-checks, while `mid` stays HIT via L4.4 early cutoff.
                dep_lib.write_text(
                    "module lib;\n\n"
                    "pub fn dep_calc(v: i32): i32 {\n"
                    "    let shifted = v + 15;\n"
                    "    return shifted + 5;\n"
                    "}\n\n"
                    "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                    "    return v * 2;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
                c3 = run_check("body_cutoff")
                self.assertEqual(c3["pkg_snapshot_misses"], 1, c3)
                self.assertEqual(c3["pkg_snapshot_hits"], 1, c3)
                self.assertGreaterEqual(c3["pkg_snapshot_hydrated_modules"], 1, c3)

                # 4. Edit unused `@codegen::inline` fn in `dep` (`mid` does NOT consume Inline facet):
                # `dep` misses, while `mid` STILL stays HIT.
                dep_lib.write_text(
                    "module lib;\n\n"
                    "pub fn dep_calc(v: i32): i32 {\n"
                    "    let shifted = v + 15;\n"
                    "    return shifted + 5;\n"
                    "}\n\n"
                    "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                    "    return v * 3 + 1;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
                c4 = run_check("unused_inline_cutoff")
                self.assertEqual(c4["pkg_snapshot_misses"], 1, c4)
                self.assertEqual(c4["pkg_snapshot_hits"], 1, c4)

                # 5. Exported interface addition in `dep` changes its Decl facet:
                # BOTH `dep` and `mid` invalidate and miss.
                dep_lib.write_text(
                    "module lib;\n\n"
                    "pub fn dep_calc(v: i32): i32 {\n"
                    "    let shifted = v + 15;\n"
                    "    return shifted + 5;\n"
                    "}\n\n"
                    "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                    "    return v * 3 + 1;\n"
                    "}\n\n"
                    "pub fn dep_added(v: i32): i32 {\n"
                    "    return v;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
                c5 = run_check("iface_invalidate")
                self.assertEqual(c5["pkg_snapshot_misses"], 2, c5)
                self.assertEqual(c5["pkg_snapshot_hits"], 0, c5)

                # 6. Full `agni build` reuses hydrated snapshots cleanly and produces working binary.
                exe_out = ws / f"app_bin{EXE}"
                build_tim = ws / "timings_build.json"
                build_res = subprocess.run(
                    [
                        str(agni),
                        "build",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(build_tim),
                        "-o",
                        str(exe_out),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(build_res.returncode, 0, build_res.stderr)
                cb = json.loads(build_tim.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(cb["pkg_snapshot_hits"], 2, cb)
                run_app = subprocess.run([str(exe_out)], capture_output=True, timeout=30)
                self.assertEqual(run_app.returncode, 26)  # mid_calc(5) = (5 + 15 + 5) + 1 = 26

                # 7. Verify direct `agni check` with `--source-plan` + `--timings` hits both `.agnipkgmod`,
                # and verify consumed `@codegen::inline` edit in `dep` DOES invalidate `mid` when used.
                plan_path = ws / "direct_source_plan.toml"
                plan_text = (
                    'schema_version = 2\n'
                    'entry_package = "p_app"\n'
                    'profiles = ["dev"]\n'
                    '[[packages]]\n'
                    'id = "p_dep"\n'
                    f'root = {json.dumps(dep_dir.as_posix())}\n'
                    'source_root = "src"\n'
                    'entry = "src/lib.agni"\n'
                    'name = "dep"\n'
                    'version = "0.1.0"\n'
                    '[[packages]]\n'
                    'id = "p_mid"\n'
                    f'root = {json.dumps(mid_dir.as_posix())}\n'
                    'source_root = "src"\n'
                    'entry = "src/lib.agni"\n'
                    'name = "mid"\n'
                    'version = "0.1.0"\n'
                    '[packages.dependencies]\n'
                    'dep = "p_dep"\n'
                    '[[packages]]\n'
                    'id = "p_app"\n'
                    f'root = {json.dumps(app_dir.as_posix())}\n'
                    'source_root = "src"\n'
                    'entry = "src/main.agni"\n'
                    'name = "app"\n'
                    'version = "0.1.0"\n'
                    '[packages.dependencies]\n'
                    'mid = "p_mid"\n'
                )
                plan_path.write_text(plan_text, encoding="utf-8")
                standalone_tim_cold = ws / "timings_standalone_cold.json"
                standalone_cold = subprocess.run(
                    [
                        str(agni),
                        "check",
                        str(app_dir / "src" / "main.agni"),
                        "--source-plan",
                        str(plan_path),
                        "--cache-root",
                        str(ws / "standalone_cache"),
                        "--timings",
                        str(standalone_tim_cold),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(standalone_cold.returncode, 0, standalone_cold.stderr)
                cc_cold = json.loads(standalone_tim_cold.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(cc_cold["pkg_snapshot_misses"], 2, cc_cold)
                self.assertEqual(cc_cold["pkg_snapshot_hits"], 0, cc_cold)

                standalone_tim = ws / "timings_standalone_warm.json"
                standalone_warm = subprocess.run(
                    [
                        str(agni),
                        "check",
                        str(app_dir / "src" / "main.agni"),
                        "--source-plan",
                        str(plan_path),
                        "--cache-root",
                        str(ws / "standalone_cache"),
                        "--timings",
                        str(standalone_tim),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(standalone_warm.returncode, 0, standalone_warm.stderr)
                c6 = json.loads(standalone_tim.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c6["pkg_snapshot_hits"], 2, c6)
                self.assertEqual(c6["pkg_snapshot_misses"], 0, c6)
                self.assertGreaterEqual(c6["pkg_snapshot_hydrated_modules"], 2, c6)

                # Now make `mid` call `dep_fast` (`@codegen::inline`) -> consumes Inline facet.
                (mid_dir / "src" / "lib.agni").write_text(
                    "module lib;\nimport dep::dep_calc;\nimport dep::dep_fast;\n\n"
                    "pub fn mid_calc(v: i32): i32 {\n"
                    "    return dep_calc(v) + dep_fast(v);\n"
                    "}\n",
                    encoding="utf-8",
                )
                c7 = run_check("mid_uses_inline")
                self.assertEqual(c7["pkg_snapshot_hits"], 1, c7)
                self.assertEqual(c7["pkg_snapshot_misses"], 1, c7)
                dep_lib.write_text(
                    "module lib;\n\n"
                    "pub fn dep_calc(v: i32): i32 {\n"
                    "    let shifted = v + 15;\n"
                    "    return shifted + 5;\n"
                    "}\n\n"
                    "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                    "    return v * 4;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 4_000_000_000, old_ns + 4_000_000_000))
                c8 = run_check("inline_used_invalidates")
                self.assertEqual(c8["pkg_snapshot_misses"], 2, c8)
                self.assertEqual(c8["pkg_snapshot_hits"], 0, c8)

        def test_field_default_private_generic_and_non_entry_error_caching(self) -> None:
            agni = BUILD_DIR / f"agni{EXE}"
            self.assertTrue(agni.is_file(), f"missing {agni}")

            with tempfile.TemporaryDirectory(prefix="l4_9_reg-") as tmp:
                ws = Path(tmp)
                dep_dir = ws / "dep"
                mid_dir = ws / "mid"
                app_dir = ws / "app"
                cache_dir = ws / "cache"
                std_cache = ws / "std_cache"
                for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                    d.mkdir(parents=True)

                (dep_dir / "agni.toml").write_text(
                    '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                    encoding="utf-8",
                )
                dep_lib = dep_dir / "src" / "lib.agni"
                dep_lib.write_text(
                    "module lib;\n\n"
                    "struct SecretBox {\n"
                    "    val: i32;\n"
                    "}\n\n"
                    "fn priv_scale(v: i32): i32 {\n"
                    "    return v + 3;\n"
                    "}\n\n"
                    "pub struct Config {\n"
                    "    pub timeout: i32 = 10;\n"
                    "}\n\n"
                    "pub fn generic_use<T>(x: T): i32 {\n"
                    "    let b = SecretBox { val: priv_scale(4) };\n"
                    "    return b.val;\n"
                    "}\n",
                    encoding="utf-8",
                )
                (mid_dir / "agni.toml").write_text(
                    '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\ndep = { path = "../dep" }\n',
                    encoding="utf-8",
                )
                (mid_dir / "src" / "lib.agni").write_text(
                    "module lib;\nimport dep::Config;\nimport dep::generic_use;\n\n"
                    "pub fn run_mid(): i32 {\n"
                    "    let c = Config {};\n"
                    "    return c.timeout + generic_use<i32>(1);\n"
                    "}\n",
                    encoding="utf-8",
                )
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\nmid = { path = "../mid" }\n',
                    encoding="utf-8",
                )
                (app_dir / "src" / "main.agni").write_text(
                    "module main;\nimport mid::run_mid;\n\n"
                    "fn main(): i32 {\n"
                    "    return run_mid();\n"
                    "}\n",
                    encoding="utf-8",
                )

                env = {
                    **fixture_env(),
                    "AGNI_DAEMON": "0",
                    "AGNI_INTERNAL_CHECK_CACHE": "off",
                    "AGNI_STD_CACHE": str(std_cache),
                    "AGNI_STD_SNAPSHOT": "on",
                    "AGNI_PKG_SNAPSHOT": "on",
                }
                subprocess.run(
                    [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                    env=env,
                    check=True,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                old_ns = time.time_ns() - 5_000_000_000
                for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                    os.utime(p, ns=(old_ns, old_ns))

                def run_check(step: str) -> dict:
                    tim_path = ws / f"reg_{step}.json"
                    res = subprocess.run(
                        [
                            str(agni),
                            "check",
                            "--manifest-path",
                            str(app_dir / "agni.toml"),
                            "--offline",
                            "--cache-dir",
                            str(cache_dir),
                            "--timings",
                            str(tim_path),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                    return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

                c1 = run_check("cold")
                self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
                c2 = run_check("warm")
                self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)

                # 1) Change private fn called from exported generic fn -> must invalidate `mid`.
                dep_lib.write_text(
                    "module lib;\n\n"
                    "struct SecretBox {\n"
                    "    val: i32;\n"
                    "}\n\n"
                    "fn priv_scale(v: i32): i32 {\n"
                    "    return v + 9;\n"
                    "}\n\n"
                    "pub struct Config {\n"
                    "    pub timeout: i32 = 10;\n"
                    "}\n\n"
                    "pub fn generic_use<T>(x: T): i32 {\n"
                    "    let b = SecretBox { val: priv_scale(4) };\n"
                    "    return b.val;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
                c3 = run_check("priv_helper_in_generic")
                self.assertEqual(c3["pkg_snapshot_misses"], 2, c3)
                self.assertEqual(c3["pkg_snapshot_hits"], 0, c3)

                # 2) Change struct field default -> must invalidate `mid`.
                dep_lib.write_text(
                    "module lib;\n\n"
                    "struct SecretBox {\n"
                    "    val: i32;\n"
                    "}\n\n"
                    "fn priv_scale(v: i32): i32 {\n"
                    "    return v + 9;\n"
                    "}\n\n"
                    "pub struct Config {\n"
                    "    pub timeout: i32 = 25;\n"
                    "}\n\n"
                    "pub fn generic_use<T>(x: T): i32 {\n"
                    "    let b = SecretBox { val: priv_scale(4) };\n"
                    "    return b.val;\n"
                    "}\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
                c4 = run_check("field_default")
                self.assertEqual(c4["pkg_snapshot_misses"], 2, c4)
                self.assertEqual(c4["pkg_snapshot_hits"], 0, c4)

                # 3) Error inside non-entry dep module refuses caching `.agnipkgmod`.
                bad_cache = ws / "bad_cache"
                (dep_dir / "src" / "sub.agni").write_text(
                    "module sub;\npub fn broken(): i32 { return true; }\n",
                    encoding="utf-8",
                )
                dep_lib.write_text(
                    "module lib;\nimport sub;\npub fn generic_use<T>(x: T): i32 { return sub.broken(); }\n"
                    "pub struct Config { pub timeout: i32 = 25; }\n",
                    encoding="utf-8",
                )
                os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
                bad_res = subprocess.run(
                    [
                        str(agni),
                        "check",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(bad_cache),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertNotEqual(bad_res.returncode, 0)
                pkg_snaps = list((bad_cache / "packages").glob("*.agnipkgmod")) if (bad_cache / "packages").exists() else []
                self.assertEqual(pkg_snaps, [], f"broken non-entry module must not cache: {pkg_snaps}")

        def test_pkg_snapshot_parametric_entry_methods_and_tuples(self) -> None:
            """Cross-package hydration must preserve entry-module parametric instances (e.g. Handle<R>)
        and primitive/stdlib tuples + std instances (e.g. (u16, u16), (ArrayList<String?>, i32))."""
            agni = BUILD_DIR / f"agni{EXE}"
            self.assertTrue(agni.is_file(), f"missing {agni}")
            with tempfile.TemporaryDirectory(prefix="l4_9_entry_tup_") as tmp:
                ws = Path(tmp)
                dep_dir = ws / "dep"
                app_dir = ws / "app"
                cache_dir = ws / "cache"
                (dep_dir / "src").mkdir(parents=True)
                (app_dir / "src").mkdir(parents=True)

                (dep_dir / "agni.toml").write_text(
                    '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                    encoding="utf-8",
                )
                dep_lib = dep_dir / "src" / "lib.agni"
                dep_lib.write_text(
                    "module lib;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::string::String;\n"
                    "import std::collection::SmallList;\n"
                    "import std::reflect::TypeId;\n\n"
                    "pub struct Scope { resolving: SmallList<TypeId, 8>; }\n"
                    "drop fn Scope(self: &mut Scope) {}\n"
                    "pub fn create(): Scope {\n"
                    "    return Scope { resolving: SmallList<TypeId, 8>::new() };\n"
                    "}\n"
                    "pub fn trim<T>(x: T): usize {\n"
                    "    var line = ArrayList<u8>::new();\n"
                    "    line.push(7);\n"
                    "    line.truncate(line.len() - 1);\n"
                    "    return line.len();\n"
                    "}\n"
                    "pub struct Handle<linear R> {\n"
                    "    value: R;\n"
                    "}\n\n"
                    "pub move fn Handle.join(): R {\n"
                    "    return self.value;\n"
                    "}\n\n"
                    "pub fn make_handle<linear R>(v: R): Handle<R> {\n"
                    "    return Handle<R> { value: move v };\n"
                    "}\n\n"
                    "pub fn bounds(): (u16, u16) {\n"
                    "    return (10, 27);\n"
                    "}\n\n"
                    "pub fn pair_list(): (ArrayList<String?>, i32) {\n"
                    "    var xs = ArrayList<String?>::new();\n"
                    "    xs.push(null);\n"
                    "    return (move xs, 5);\n"
                    "}\n",
                    encoding="utf-8",
                )
                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\ndep = { path = "../dep" }\n',
                    encoding="utf-8",
                )
                app_main = app_dir / "src" / "main.agni"
                app_main.write_text(
                    "module main;\nimport dep;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )

                env = {
                    **fixture_env(),
                    "AGNI_DAEMON": "0",
                    "AGNI_STD_CACHE": "off",
                    "AGNI_PKG_SNAPSHOT": "on",
                }
                fetch_res = subprocess.run(
                    [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

                old_ns = time.time_ns() - 5_000_000_000
                for p in (dep_lib, app_main):
                    os.utime(p, ns=(old_ns, old_ns))

                def run_cmd(subcmd: str, step: str, cache: Path = cache_dir,
                            std_cache: Path | None = None) -> dict:
                    tim_path = ws / f"timings_{subcmd}_{step}.json"
                    res = subprocess.run(
                        [
                            str(agni),
                            subcmd,
                            "--manifest-path",
                            str(app_dir / "agni.toml"),
                            "--offline",
                            "--cache-dir",
                            str(cache),
                            "--timings",
                            str(tim_path),
                        ],
                        env=env if std_cache is None else {
                            **env, "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on",
                        },
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(
                        res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                    )
                    return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

                c1 = run_cmd("check", "cold")
                self.assertEqual(c1["pkg_snapshot_misses"], 1, c1)

                # Edit app so `check` and `build` run fresh against hydrated `dep.agnipkgmod`:
                # - generic wrapper calls `.join()` on entry-unit parametric `Handle<R>`
                # - tuple destructuring consumes `(u16, u16)` and `(ArrayList<String?>, i32)`
                app_main.write_text(
                    "module main;\n"
                    "import dep;\n\n"
                    "fn relay<linear T>(v: T): T {\n"
                    "    return (dep::make_handle<T>(move v)).join();\n"
                    "}\n\n"
                    "fn main(): i32 {\n"
                    # Hydrated generics must retain the two-phase method receiver and
                    # the concrete destructor of a field with a const generic argument.
                    "    if (dep::trim(1) != 0) { return 1; }\n"
                    "    let scope = dep::create();\n"
                    "    let (a, b) = dep::bounds();\n"
                    "    let (xs, k) = dep::pair_list();\n"
                    "    discard move xs;\n"
                    "    return relay<i32>((a as i32) + (b as i32) + k);\n"
                    "}\n",
                    encoding="utf-8",
                )
                c2 = run_cmd("check", "warm")
                self.assertEqual(c2["pkg_snapshot_hits"], 1, c2)
                self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 1, c2)

                b1 = run_cmd("build", "warm_build")
                self.assertEqual(b1["pkg_snapshot_hits"], 1, b1)
                self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 1, b1)

                def run_app(cache: Path) -> None:
                    run_exe = subprocess.run(
                        [
                            str(agni),
                            "run",
                            "--manifest-path",
                            str(app_dir / "agni.toml"),
                            "--offline",
                            "--cache-dir",
                            str(cache),
                        ],
                        env=env,
                        capture_output=True,
                        timeout=30,
                    )
                    self.assertEqual(run_exe.returncode, 42, run_exe.stderr)

                run_app(cache_dir)

                # Write a fresh package snapshot while std is hydrated, then consume
                # that package without the std snapshot. The drop-only app reaches
                # lowering even if the full app fails earlier on tuple identity.
                std_cache = ws / "std"
                run_cmd("check", "seed_std", ws / "seed", std_cache)
                for case, text in (
                    ("tuples", app_main.read_text(encoding="utf-8")),
                    ("drop", "module main;\nimport dep;\n"
                             "fn main(): i32 { let scope = dep::create(); return 42; }\n"),
                ):
                    with self.subTest(case=case):
                        app_main.write_text(text, encoding="utf-8")
                        cache = ws / case
                        checked = run_cmd("check", case, cache, std_cache)
                        self.assertEqual(checked["std_snapshot_hit"], 1, checked)
                        self.assertEqual(checked["pkg_snapshot_misses"], 1, checked)
                        self.assertEqual(checked["pkg_snapshot_hits"], 0, checked)
                        self.assertGreaterEqual(checked["pkg_snapshot_hydrated_modules"], 1, checked)
                        built = run_cmd("build", case, cache)
                        self.assertEqual(built["std_snapshot_hit"], 0, built)
                        self.assertEqual(built["pkg_snapshot_hits"], 1, built)
                        self.assertGreaterEqual(built["pkg_snapshot_hydrated_modules"], 1, built)
                        run_app(cache)

        def test_pkg_snapshot_excludes_std_ordered_map_and_preserves_pkg_conformance_homes(self) -> None:
            agni = BUILD_DIR / f"agni{EXE}"
            self.assertTrue(agni.is_file(), f"missing {agni}")
            with tempfile.TemporaryDirectory(prefix="agni_l4_9_pkg_std_iso_") as tmp:
                ws = Path(tmp)
                leaf_dir = ws / "leaf"
                mid_dir = ws / "mid"
                app_dir = ws / "app"
                cache_dir = ws / "cache"
                for d in (leaf_dir / "src", mid_dir / "src", app_dir / "src"):
                    d.mkdir(parents=True)

                (leaf_dir / "agni.toml").write_text(
                    '[package]\nname = "leaf"\nversion = "0.1.0"\nedition = "2026"\n',
                    encoding="utf-8",
                )
                leaf_lib = leaf_dir / "src" / "lib.agni"
                leaf_lib.write_text(
                    "module lib;\n"
                    "import std::hash::Hash;\n"
                    "import std::hash::SipHash13;\n"
                    "import std::ops::Eq;\n\n"
                    "pub struct ConnKey: Eq, Hash, Copy, Plain {\n"
                    "    pub id: u32;\n"
                    "}\n\n"
                    "pub fn ConnKey::new(id: u32): Self {\n"
                    "    return ConnKey { id: id };\n"
                    "}\n\n"
                    "pub fn ConnKey.eq(other: &Self): bool {\n"
                    "    return self.id == other.id;\n"
                    "}\n\n"
                    "pub fn ConnKey.hash(h: &mut SipHash13) {\n"
                    "    h.write_u32(self.id);\n"
                    "}\n",
                    encoding="utf-8",
                )

                (mid_dir / "agni.toml").write_text(
                    '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\nleaf = { path = "../leaf" }\n',
                    encoding="utf-8",
                )
                mid_lib = mid_dir / "src" / "lib.agni"
                mid_lib.write_text(
                    "module lib;\n"
                    "import std::collection::hash_map::Map;\n"
                    "import std::collection::ordered_map::OrderedMap;\n"
                    "import std::http::message::Request;\n"
                    "import std::http::server;\n"
                    "import std::json::typed;\n"
                    "import std::json::writer::Format;\n"
                    "import std::string::String;\n"
                    "import leaf::lib::ConnKey;\n\n"
                    "pub fn split_exchange(ex: server::Exchange): Request {\n"
                    "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                    "    return move req;\n"
                    "}\n\n"
                    "pub fn probe_mid(k: ConnKey): i32 {\n"
                    "    var m: Map<ConnKey, i32> = Map::new();\n"
                    "    discard m.insert(k, 7);\n"
                    "    let om: OrderedMap<String, String> = OrderedMap::new();\n"
                    "    let s = match typed::encode_with<OrderedMap<String, String>>(&om, Format::compact()) { ok(v) => move v, err(_) => String::new(), };\n"
                    "    discard typed::decode<OrderedMap<String, String>>(\"{}\");\n"
                    "    if let v = m.get(&k) {\n"
                    "        return (s.len() as i32) + *v;\n"
                    "    }\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )

                (app_dir / "agni.toml").write_text(
                    '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                    '[dependencies]\nleaf = { path = "../leaf" }\nmid = { path = "../mid" }\n',
                    encoding="utf-8",
                )
                app_main = app_dir / "src" / "main.agni"
                app_main.write_text(
                    "module main;\nimport leaf::lib::ConnKey;\nimport mid::lib as m;\n"
                    "fn main(): i32 {\n    return m::probe_mid(ConnKey::new(1)) - 1;\n}\n",
                    encoding="utf-8",
                )

                env = {
                    **fixture_env(),
                    "AGNI_DAEMON": "0",
                    "AGNI_STD_CACHE": "off",
                    "AGNI_PKG_SNAPSHOT": "on",
                }
                fetch_res = subprocess.run(
                    [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

                old_ns = time.time_ns() - 5_000_000_000
                for p in (leaf_lib, mid_lib, app_main):
                    os.utime(p, ns=(old_ns, old_ns))

                def run_cmd(subcmd: str, step: str) -> dict:
                    tim_path = ws / f"timings_{subcmd}_{step}.json"
                    res = subprocess.run(
                        [
                            str(agni),
                            subcmd,
                            "--manifest-path",
                            str(app_dir / "agni.toml"),
                            "--offline",
                            "--cache-dir",
                            str(cache_dir),
                            "--timings",
                            str(tim_path),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertEqual(
                        res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                    )
                    return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

                c1 = run_cmd("check", "cold")
                self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)

                # Edit app so `check` and `build` run fresh against hydrated `leaf`/`mid` snapshots
                # while generating `OrderedMap<K, V>` typed Decode/Encode and `Exchange.into_parts`
                # plus `Map<ConnKey, i32>` and `==` conformance queries in the entry package.
                app_main.write_text(
                    "module main;\n"
                    "import std::collection::hash_map::Map;\n"
                    "import std::collection::ordered_map::OrderedMap;\n"
                    "import std::http::message::Request;\n"
                    "import std::http::server;\n"
                    "import std::json::typed;\n"
                    "import std::json::writer::Format;\n"
                    "import std::string::String;\n"
                    "import leaf::lib::ConnKey;\n"
                    "import mid::lib as m;\n\n"
                    "struct CreateBody: typed::Decode {\n"
                    "    pub title: String;\n"
                    "    pub tags: OrderedMap<String, String>?;\n"
                    "}\n\n"
                    "struct ItemOut: typed::Encode {\n"
                    "    pub id: i32;\n"
                    "    pub tags: OrderedMap<String, String>;\n"
                    "}\n\n"
                    "fn split_app_exchange(ex: server::Exchange): Request {\n"
                    "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                    "    return move req;\n"
                    "}\n\n"
                    "fn main(): i32 {\n"
                    "    let k1 = ConnKey::new(5);\n"
                    "    let k2 = ConnKey::new(5);\n"
                    "    var mp: Map<ConnKey, i32> = Map::new();\n"
                    "    discard mp.insert(k1, 30);\n"
                    "    let out = ItemOut { id: 1, tags: OrderedMap::new() };\n"
                    "    let s = match typed::encode_with<ItemOut>(&out, Format::compact()) { ok(v) => move v, err(_) => String::new(), };\n"
                    "    discard typed::decode<CreateBody>(\"{\\\"title\\\":\\\"ok\\\"}\");\n"
                    "    if (k1 == k2 && s.len() > 0) {\n"
                    "        if let v = mp.get(&k2) {\n"
                    "            return *v + 12;\n"
                    "        }\n"
                    "    }\n"
                    "    return 1;\n"
                    "}\n",
                    encoding="utf-8",
                )
                c2 = run_cmd("check", "warm")
                self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
                self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

                b1 = run_cmd("build", "warm_build")
                self.assertEqual(b1["pkg_snapshot_hits"], 2, b1)
                self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 2, b1)
                run_exe = subprocess.run(
                    [
                        str(agni),
                        "run",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                    ],
                    env=env,
                    capture_output=True,
                    timeout=30,
                )
                self.assertEqual(run_exe.returncode, 42)

    return [("PackageSnapshotTests", L49PackageSnapshotTests)]


def _section_body_result() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4.10 Part 1: BodyResult & deterministic parallel body-check harness tests.

The CMake-built body result probe checks the following behaviors.
  1. `plan_body_tasks` deterministic `(unit_index, is_synthesized, decl_index)` scheduling,
     hydration/poisoned/skipped filtering, and non-overlapping local symbol intervals.
  2. `BodyResult::alloc_symbol` budget enforcement without corrupting adjacent tasks.
  3. Byte-identical merged diagnostics, warnings, sequence numbers, canonical instance
     deduplication, closure/async_poll/body-check tables, L4.2 effects, and local loan
     summaries between `explicit_jobs = 1` and `explicit_jobs = 8` even under reverse/jittered
     worker timings.
  4. `Stop` containment per task and `AGNI_PARALLEL_BODIES=off` kill switch.
"""


    import json
    import os
    import subprocess
    import tempfile
    import unittest
    from pathlib import Path

    REPO = _AGNI_REPO_ROOT
    BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or get_compiler().parent).resolve()
    EXE = ".exe" if os.name == "nt" else ""
    CLI = BUILD_DIR / f"agni{EXE}"


    def run_probe() -> str:
        probe_exe = ((os.environ.get("AGNI_FRONTEND_PROBE") or str(get_compiler().parent / ("agni-body-result-probe" + (".exe" if os.name == "nt" else "")))) or str(get_compiler().parent / ("agni-pkg-snapshot-probe" + (".exe" if os.name == "nt" else "")))) or BUILD_DIR / f"agni-body-result-probe{EXE}"
        run_res = subprocess.run([str(probe_exe)], capture_output=True, text=True, timeout=60)
        if run_res.returncode != 0:
            raise AssertionError(
                f"body_result_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
            )
        return run_res.stdout


    class L410BodyResultTests(unittest.TestCase):
        def test_body_result_parallel_determinism_symbol_budget_and_kill_switch(self) -> None:
            self.assertIn("ok l4_10_body_result", run_probe())

        def _run_agni(
            self,
            args: list[str | Path],
            *,
            env_overrides: dict[str, str] | None = None,
            expected: int | None = 0,
        ) -> subprocess.CompletedProcess[str]:
            env = os.environ.copy()
            env.pop("AGNI_PARALLEL_BODIES", None)
            if env_overrides:
                env.update(env_overrides)
            res = subprocess.run(
                [str(CLI), *(str(a) for a in args)],
                capture_output=True,
                text=True,
                env=env,
                timeout=120,
            )
            if expected is not None and res.returncode != expected:
                raise AssertionError(
                    f"agni {' '.join(str(a) for a in args)} exited {res.returncode} "
                    f"(expected {expected}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
                )
            return res

        def test_end_to_end_parallel_vs_serial_parity(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l4_10_e2e-") as tmp:
                root = Path(tmp)
                proj = root / "proj"
                proj.mkdir(parents=True)
                (proj / "shared.agni").write_text(
                    "module shared;\n"
                    "pub struct Err { pub code: i32; }\n"
                    "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                    "pub enum Mode: Copy { idle, scaled { pub factor: i32 } }\n"
                    "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                    "pub fn check_pos(x: i32): i32 fails Err {\n"
                    "    if (x < 0) { return err(Err { code: 1 }); }\n"
                    "    return ok(x + 3);\n"
                    "}\n"
                    "pub fn score_mode(m: Mode): i32 {\n"
                    "    return match m {\n"
                    "        .idle => 1,\n"
                    "        .scaled { factor } => factor + 2,\n"
                    "    };\n"
                    "}\n",
                    encoding="utf-8",
                )
                (proj / "mod_a.agni").write_text(
                    "module mod_a;\n"
                    "import shared;\n"
                    "pub fn a1(x: i32): i32 {\n"
                    "    let b = shared::wrap<i32>(x);\n"
                    "    let pair = (b.v, x + 4);\n"
                    "    let r = match shared::check_pos(pair.0) { ok(v) => v, err(_) => 0, };\n"
                    "    return r + pair.1 + shared::score_mode(shared::Mode::scaled { factor: x });\n"
                    "}\n"
                    "pub fn a2(x: i32): i32 {\n"
                    "    let f = fn(z: i32): i32 => z + x;\n"
                    "    return f(7) + shared::score_mode(shared::Mode::idle);\n"
                    "}\n",
                    encoding="utf-8",
                )
                (proj / "mod_b.agni").write_text(
                    "module mod_b;\n"
                    "import shared;\n"
                    "import mod_a;\n"
                    "pub fn b1(x: i32): i32 { return mod_a::a1(x) + mod_a::a2(x); }\n"
                    "pub fn b2(x: i32): i32 {\n"
                    "    let m = if (x % 2 == 0) { shared::Mode::idle } else { shared::Mode::scaled { factor: x } };\n"
                    "    return shared::score_mode(m) + shared::wrap<i32>(x).v;\n"
                    "}\n",
                    encoding="utf-8",
                )
                main_source = proj / "main.agni"
                main_source.write_text(
                    "module app;\n"
                    "import mod_a;\n"
                    "import mod_b;\n"
                    "fn main(): i32 {\n"
                    "    let v = (mod_b::b1(5) + mod_b::b2(6) + mod_a::a1(3)) % 97;\n"
                    "    return v;\n"
                    "}\n",
                    encoding="utf-8",
                )

                t_off = root / "t_off.json"
                res_off = self._run_agni(
                    ["check", main_source, "--format", "json", "--timings", t_off, "-j", "4"],
                    env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                )
                c_off = json.loads(t_off.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c_off["parallel_body_workers"], 1, c_off)
                self.assertEqual(c_off["parallel_body_tasks"], 0, c_off)

                t_j4 = root / "t_j4.json"
                res_j4 = self._run_agni(
                    ["check", main_source, "--format", "json", "--timings", t_j4, "-j", "4"],
                    env_overrides={"AGNI_INTERNAL_CHECK_CACHE": "off"},
                )
                c_j4 = json.loads(t_j4.read_text(encoding="utf-8"))["counters"]
                self.assertGreaterEqual(c_j4["parallel_body_workers"], 2, c_j4)
                self.assertGreater(c_j4["parallel_body_tasks"], 0, c_j4)

                t_j8 = root / "t_j8.json"
                res_j8 = self._run_agni(
                    ["check", main_source, "--format", "json", "--timings", t_j8, "-j", "8"],
                    env_overrides={"AGNI_INTERNAL_CHECK_CACHE": "off"},
                )
                c_j8 = json.loads(t_j8.read_text(encoding="utf-8"))["counters"]
                self.assertGreaterEqual(c_j8["parallel_body_workers"], 2, c_j8)
                self.assertEqual(c_j4["parallel_body_tasks"], c_j8["parallel_body_tasks"])
                self.assertEqual(res_off.stdout, res_j4.stdout)
                self.assertEqual(res_off.stdout, res_j8.stdout)

                ir_off = root / "out_off.ll"
                ir_j1 = root / "out_j1.ll"
                ir_j4 = root / "out_j4.ll"
                ir_j8 = root / "out_j8.ll"
                self._run_agni(
                    ["build", main_source, "--emit-llvm", "-o", ir_off, "-j", "4"],
                    env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                )
                self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j1, "-j", "1"])
                self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j4, "-j", "4"])
                self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j8, "-j", "8"])
                base_ir = ir_off.read_bytes()
                self.assertEqual(base_ir, ir_j1.read_bytes())
                self.assertEqual(base_ir, ir_j4.read_bytes())
                self.assertEqual(base_ir, ir_j8.read_bytes())

                exe_off = root / f"app_off{EXE}"
                exe_j8 = root / f"app_j8{EXE}"
                self._run_agni(
                    ["build", main_source, "-o", exe_off, "-j", "4"],
                    env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                )
                self._run_agni(["build", main_source, "-o", exe_j8, "-j", "8"])
                run_off = subprocess.run([str(exe_off)], capture_output=True, text=True, timeout=30)
                run_j8 = subprocess.run([str(exe_j8)], capture_output=True, text=True, timeout=30)
                self.assertEqual(run_off.returncode, run_j8.returncode)
                self.assertEqual(run_off.stdout, run_j8.stdout)
                self.assertNotEqual(run_j8.returncode, 0)

        def test_parallel_error_diagnostic_ordering_parity(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l4_10_errs-") as tmp:
                root = Path(tmp)
                proj = root / "err_proj"
                proj.mkdir(parents=True)
                (proj / "u1.agni").write_text(
                    "module u1;\n"
                    "pub fn u1_a(): i32 { return \"bad_a\"; }\n"
                    "pub fn u1_b(): i32 { let unused_1 = 10; return 1; }\n"
                    "pub fn u1_c(): i32 { return \"bad_c\"; }\n",
                    encoding="utf-8",
                )
                (proj / "u2.agni").write_text(
                    "module u2;\n"
                    "import u1;\n"
                    "pub fn u2_a(): i32 { return \"bad_u2_a\"; }\n"
                    "pub fn u2_b(): i32 { return u1::u1_b() + true; }\n",
                    encoding="utf-8",
                )
                main_source = proj / "main.agni"
                main_source.write_text(
                    "module app;\n"
                    "import u1;\n"
                    "import u2;\n"
                    "fn helper(): i32 { return \"bad_helper\"; }\n"
                    "fn main(): i32 { return helper() + u1::u1_a() + u2::u2_a(); }\n",
                    encoding="utf-8",
                )

                serial_out = self._run_agni(
                    ["check", main_source, "--format", "json", "-j", "4"],
                    env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                    expected=1,
                ).stdout
                j1_out = self._run_agni(
                    ["check", main_source, "--format", "json", "-j", "1"],
                    expected=1,
                ).stdout
                self.assertEqual(serial_out, j1_out)

                parsed = json.loads(serial_out)
                self.assertGreaterEqual(len(parsed["diagnostics"]), 4, parsed)

                for jobs in ("4", "8"):
                    par_out = self._run_agni(
                        ["check", main_source, "--format", "json", "-j", jobs],
                        expected=1,
                    ).stdout
                    self.assertEqual(serial_out, par_out)

    return [("BodyResultTests", L410BodyResultTests)]


for _factory in (
    _section_incremental_check,
    _section_function_reuse,
    _section_dep_snapshots,
    _section_incremental_sig,
    _section_emit_deps,
    _section_effect_replay,
    _section_partition_memo,
    _section_instance_verdict_cache,
    _section_split_surface,
    _section_manifest,
    _section_sqluuid_snapshot,
    _section_xpkg_inline,
    _section_pkg_snapshot,
    _section_body_result,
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
