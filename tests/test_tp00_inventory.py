"""Test-Perf P00 verification: inventory export, inner case enumeration, accounting, and evidence."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.accounting import (
    AccountingSummary,
    reconcile_obligations,
    verify_two_jobs,
)
from test_perf.evidence import (
    empty_evidence,
    summarize_paired_samples,
    validate_evidence,
)
from test_perf.inventory import (
    ISOLATED_FRESH_ONLY,
    export_ctest_inventory,
    parse_ctest_json,
)

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))


class TestTP00InventoryAndAccounting(unittest.TestCase):
    def test_01_ctest_inventory_export_fast(self):
        if not (BUILD_DIR / "CTestTestfile.cmake").exists():
            self.skipTest("build-release CTestTestfile.cmake not present")
        inv = export_ctest_inventory(BUILD_DIR, config="Fast", label_regex="^fast$")
        entries = inv["tests"]
        self.assertGreater(len(entries), 100)
        names = [e["name"] for e in entries]
        self.assertEqual(len(names), len(set(names)), "duplicate CTest names in Fast inventory")
        sample = entries[0]
        self.assertEqual(sample["config"], "Fast")
        self.assertTrue(sample["command_digest"])
        self.assertIn("litmus", ISOLATED_FRESH_ONLY)

    def test_02_duplicate_ctest_name_rejected(self):
        dup_json = {
            "tests": [
                {"name": "dup-test", "command": ["echo", "1"], "properties": []},
                {"name": "dup-test", "command": ["echo", "2"], "properties": []},
            ]
        }
        with self.assertRaises(ValueError):
            parse_ctest_json(dup_json, config="Fast")

    def test_03_inner_case_enumeration_fmt_and_safety_lint(self):
        for flag, expected_suite in (
            ([], "fmt-lexer"),
            (["--layout"], "fmt-layout"),
            (["--render"], "fmt-render"),
        ):
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--list-cases", *flag],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            )
            data = json.loads(proc.stdout)
            self.assertEqual(data["schema"], "agni-case-inventory/1")
            self.assertEqual(data["suite"], expected_suite)
            self.assertEqual(data["count"], len(data["cases"]))
            self.assertGreater(data["count"], 50)
            ids = [c["id"] for c in data["cases"]]
            self.assertEqual(len(ids), len(set(ids)), f"duplicate IDs in {expected_suite}")

        lint_proc = subprocess.run(
            [sys.executable, str(ROOT / "tests" / "test_lc4_safety_lint.py"), "--list-cases"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
        lint_data = json.loads(lint_proc.stdout)
        self.assertEqual(lint_data["schema"], "agni-case-inventory/1")
        self.assertEqual(lint_data["suite"], "lc4-safety-lint")
        self.assertEqual(lint_data["targets"], ["windows-x64", "linux-x64", "macos-arm64"])
        self.assertGreater(lint_data["std_file_count"], 5)
        std_cases = [c for c in lint_data["cases"] if c["kind"] == "std_target_check"]
        self.assertEqual(len(std_cases), lint_data["std_file_count"] * 3)

    def test_04_verify_two_jobs_fault_injection_v01_v02(self):
        common = {"llvm-smoke", "ergonomics-s09-lowering", "sanitize-address", "vendor-stage"}
        smoke = {"conformance-smoke-0", "conformance-smoke-1", "conformance-smoke-2"}
        controls = {"gates-timeout-scale", "heavy-gate-lock"}
        inv = sorted(common | smoke | controls | {"fmt-lexer", "fmt-layout", "fmt-render", "lc4-safety-lint"})
        job0 = sorted(common | {"conformance-smoke-0", "conformance-smoke-2", "gates-timeout-scale", "fmt-lexer", "fmt-layout"})
        job1 = sorted(common | {"conformance-smoke-1", "heavy-gate-lock", "fmt-render", "lc4-safety-lint"})
        verify_two_jobs(inv, job0, job1, common=common, smoke=smoke, controls=controls)

        # V01: missing case
        with self.assertRaises(ValueError):
            verify_two_jobs(inv, [x for x in job0 if x != "fmt-lexer"], job1, common=common, smoke=smoke, controls=controls)
        # V01: duplicate non-common case
        with self.assertRaises(ValueError):
            verify_two_jobs(inv, job0 + ["fmt-render"], job1, common=common, smoke=smoke, controls=controls)
        # V01: renamed / extra unknown case
        with self.assertRaises(ValueError):
            verify_two_jobs(inv, job0 + ["bogus-case"], job1, common=common, smoke=smoke, controls=controls)
        # V02: missing COMMON replica on job1
        with self.assertRaises(ValueError):
            verify_two_jobs(inv, job0, [x for x in job1 if x != "llvm-smoke"], common=common, smoke=smoke, controls=controls)
        # V02: missing SMOKE coverage on job1
        j0_all_smoke = sorted(set(job0) | {"conformance-smoke-1"})
        j1_no_smoke = [x for x in job1 if x != "conformance-smoke-1"]
        with self.assertRaises(ValueError):
            verify_two_jobs(inv, j0_all_smoke, j1_no_smoke, common=common, smoke=smoke, controls=controls)

    def test_05_accounting_reconciliation_and_v03_faults(self):
        summary = AccountingSummary(
            inventory=10,
            selected=8,
            user_filtered=2,
            out_of_scope=0,
            fresh_pass=7,
            fresh_fail=0,
            skipped=1,
            reused=0,
            infra_error=0,
            cancelled=0,
            unstarted=0,
        )
        self.assertEqual(summary.verify(require_complete_fresh=True), [])

        # Certified cache hit is rejected when fresh-complete is required.
        bad_reuse = AccountingSummary(
            inventory=2, selected=2, user_filtered=0, out_of_scope=0,
            fresh_pass=1, fresh_fail=0, skipped=0, reused=1,
            infra_error=0, cancelled=0, unstarted=0,
        )
        self.assertTrue(bad_reuse.verify(require_complete_fresh=True))

        # V03: reconcile_obligations catches unapproved skip and missing obligation.
        ok_summary, ok_errs = reconcile_obligations(
            ["a", "b", "c"],
            {"a": "fresh_pass", "b": "fresh_pass", "c": "skipped"},
            allowed_skips={"c"},
        )
        self.assertEqual(ok_errs, [])
        self.assertEqual(ok_summary.fresh_pass, 2)
        self.assertEqual(ok_summary.skipped, 1)

        _, skip_errs = reconcile_obligations(
            ["a", "b"],
            {"a": "fresh_pass", "b": "skipped"},
            allowed_skips=set(),
        )
        self.assertTrue(any("unapproved skip" in e for e in skip_errs))

        _, missing_errs = reconcile_obligations(["a", "b"], {"a": "fresh_pass"})
        self.assertTrue(any("missing obligations" in e for e in missing_errs))

    def test_06_paired_evidence_bootstrap_and_validation(self):
        samples = [
            {"pair_id": i, "base_ms": b, "cand_ms": c, "base_rc": 0, "cand_rc": 0}
            for i, (b, c) in enumerate([(10.0, 7.0), (10.2, 7.1), (9.8, 6.9), (10.1, 7.0), (9.9, 7.2)])
        ]
        stats = summarize_paired_samples(samples, seed=42)
        self.assertGreater(stats["speedup"], 1.3)
        self.assertLess(stats["interval95"][1], 0.85)
        rec = empty_evidence("P00", "synthetic-check", "W00")
        rec["status"] = "completed"
        rec["decision"] = "adopt"
        rec["accounting"] = {
            "selected": 10, "fresh_pass": 10, "fresh_fail": 0, "skipped": 0,
            "reused": 0, "infra_error": 0, "cancelled": 0, "unstarted": 0,
        }
        rec["comparison"] = {"missing": 0, "unexpected": 0, "mismatches": 0}
        rec["paired_samples"] = samples
        rec["summary"] = stats
        self.assertEqual(validate_evidence(rec, require_adopted=True), [])


if __name__ == "__main__":
    unittest.main()
