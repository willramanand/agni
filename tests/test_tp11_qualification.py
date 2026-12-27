"""Test-Perf P11 qualification: rollback switches (V30), end-to-end doc/test matrix integrity."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.fixtures import FixtureRecipe, FixtureRegistry
from test_perf.verdict_cache import LocalVerdictCache, VerdictKeyInputs

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))


class TestTP11QualificationAndRollback(unittest.TestCase):
    def test_01_all_phase_architecture_docs_and_suites_present(self):
        expected_docs = [
            "test-perf-p00-inventory.md",
            "test-perf-p01-scheduling.md",
            "test-perf-p02-corpus-runners.md",
            "test-perf-p03-in-process.md",
            "test-perf-p04-workers.md",
            "test-perf-p05-fixtures.md",
            "test-perf-p06-impact.md",
            "test-perf-p07-verdict-cache.md",
            "test-perf-p08-incremental-test.md",
            "test-perf-p09-cli-watch.md",
            "test-perf-p10-ci.md",
            "test-perf-p11-qualification.md",
        ]
        for doc in expected_docs:
            p = ROOT / "docs" / "architecture" / doc
            self.assertTrue(p.is_file(), f"missing doc: {p}")
            head = p.read_text(encoding="utf-8").splitlines()[:4]
            self.assertTrue(any("Status — implemented." in line for line in head), f"missing status in {doc}")

        expected_tests = [
            "test_tp00_inventory.py",
            "test_tp01_scheduling.py",
            "test_tp02_corpus_runners.py",
            "test_tp03_in_process.py",
            "test_tp04_workers.py",
            "test_tp05_fixtures.py",
            "test_tp06_impact.py",
            "test_tp07_verdict_cache.py",
            "test_tp08_incremental_test.py",
            "test_tp09_cli_watch.py",
            "test_tp10_ci.py",
            "test_tp11_qualification.py",
        ]
        for test_file in expected_tests:
            self.assertTrue((ROOT / "tests" / test_file).is_file(), f"missing test: {test_file}")

    def test_02_rollback_and_namespace_downgrade_switches_v30(self):
        # 1. Scheduler legacy kill-switch via AGNI_FAST_PLAN_MODE=legacy
        if (BUILD_DIR / "CTestTestfile.cmake").exists():
            env = dict(os.environ, AGNI_FAST_PLAN_MODE="legacy")
            res = subprocess.run(
                [sys.executable, str(ROOT / "scripts" / "ci_linux_fast.py"), str(BUILD_DIR), "0", "--dry-run"],
                cwd=ROOT,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("mode=legacy", res.stdout)

        # 2. Verdict cache mode="off" and namespace switch invalidate immediately without deleting user state.
        with tempfile.TemporaryDirectory(prefix="tp11-rb-") as td:
            root = Path(td)
            inp = VerdictKeyInputs(
                case_id="c1",
                family="fmt-lexer-case",
                variant="default",
                test_impl_digest="i1",
                oracle_digest="o1",
                options={},
                toolchain_digest="t1",
                stdlib_digest="s1",
                target="linux-x64",
                profile="release",
                sanitizer="none",
                source_closure_digests={"a.agni": "h1"},
                fixture_digest="f1",
                absent_paths=(),
                relevant_env={},
                execution_mode="batch",
                isolation_mode="reset",
            )
            c_use = LocalVerdictCache(root, mode="use", namespace="v1", audit_rate=0.0)
            self.assertTrue(c_use.publish(inp, outcome="fresh_pass", elapsed_ms=1.0, output_digest="d"))
            self.assertEqual(c_use.lookup(inp).status, "hit")

            c_off = LocalVerdictCache(root, mode="off", namespace="v1")
            self.assertEqual(c_off.lookup(inp).status, "disabled")

            c_ns2 = LocalVerdictCache(root, mode="use", namespace="v2", audit_rate=0.0)
            self.assertEqual(c_ns2.lookup(inp).status, "miss")

            # 3. Fixture allow_reuse=False rebuilds cleanly.
            reg = FixtureRegistry(root / "fixtures")
            recipe = FixtureRecipe("f", "p", "1", "tc", "dev", {"a": "1"})
            calls = 0

            def mk(d: Path) -> None:
                nonlocal calls
                calls += 1
                (d / "x.txt").write_text("ok", encoding="utf-8")

            reg.ensure_published(recipe, mk, allow_reuse=True)
            reg.ensure_published(recipe, mk, allow_reuse=True)
            self.assertEqual(calls, 1)
            reg.ensure_published(recipe, mk, allow_reuse=False)
            self.assertEqual(calls, 2)


if __name__ == "__main__":
    unittest.main()
