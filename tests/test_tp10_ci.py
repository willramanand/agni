"""Test-Perf P10 verification: CI lane aggregation, lost-lane, mixed-commit, and skip faults (V28)."""

from __future__ import annotations

from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.ci_aggregate import aggregate_ci_lanes


def _sample_plan():
    return {
        "schema": "agni-test-plan/1",
        "num_jobs": 2,
        "plan_digest": "digest-abc123",
        "assignments": [
            ["llvm-smoke", "conformance-smoke-0", "fmt-lexer", "editor-grammars"],
            ["llvm-smoke", "conformance-smoke-1", "fmt-layout"],
        ],
    }


def _sample_lanes(commit="deadbeef", digest="digest-abc123"):
    return [
        {
            "lane_index": 0,
            "commit": commit,
            "plan_digest": digest,
            "lane_status": "completed",
            "elapsed_seconds": 410.0,
            "results": [
                {"name": "llvm-smoke", "status": "fresh_pass"},
                {"name": "conformance-smoke-0", "status": "fresh_pass"},
                {"name": "fmt-lexer", "status": "fresh_pass"},
                {"name": "editor-grammars", "status": "skipped"},
            ],
        },
        {
            "lane_index": 1,
            "commit": commit,
            "plan_digest": digest,
            "lane_status": "completed",
            "elapsed_seconds": 395.0,
            "results": [
                {"name": "llvm-smoke", "status": "fresh_pass"},
                {"name": "conformance-smoke-1", "status": "fresh_pass"},
                {"name": "fmt-layout", "status": "fresh_pass"},
            ],
        },
    ]


class TestTP10CIAggregation(unittest.TestCase):
    def test_01_clean_two_lane_aggregation_passes(self):
        agg = aggregate_ci_lanes(_sample_plan(), _sample_lanes(), expected_commit="deadbeef")
        self.assertTrue(agg["passed"], agg["errors"])
        self.assertEqual(agg["totals"]["fresh_pass"], 6)
        self.assertEqual(agg["totals"]["skipped"], 1)
        self.assertEqual(agg["critical_path_seconds"], 410.0)
        self.assertLessEqual(agg["imbalance_ratio"], 0.05)

    def test_02_adversarial_v28_faults_all_rejected(self):
        plan = _sample_plan()

        # Lost lane
        lost = aggregate_ci_lanes(plan, [_sample_lanes()[0]], expected_commit="deadbeef")
        self.assertFalse(lost["passed"])
        self.assertTrue(any("lost CI lane" in e for e in lost["errors"]))

        # Mixed commit SHA
        lanes_commit = _sample_lanes()
        lanes_commit[1]["commit"] = "othercommit"
        mixed = aggregate_ci_lanes(plan, lanes_commit, expected_commit="deadbeef")
        self.assertFalse(mixed["passed"])
        self.assertTrue(any("commit mismatch" in e for e in mixed["errors"]))

        # Stale plan digest
        lanes_digest = _sample_lanes()
        lanes_digest[0]["plan_digest"] = "stale-digest"
        stale = aggregate_ci_lanes(plan, lanes_digest, expected_commit="deadbeef")
        self.assertFalse(stale["passed"])
        self.assertTrue(any("stale plan_digest" in e for e in stale["errors"]))

        # Cancelled lane never treated as pass
        lanes_cancel = _sample_lanes()
        lanes_cancel[1]["lane_status"] = "cancelled"
        cancelled = aggregate_ci_lanes(plan, lanes_cancel, expected_commit="deadbeef")
        self.assertFalse(cancelled["passed"])
        self.assertTrue(any("did not complete cleanly" in e for e in cancelled["errors"]))

        # Duplicate replica on lane 1
        lanes_dup = _sample_lanes()
        lanes_dup[1]["results"].append({"name": "fmt-layout", "status": "fresh_pass"})
        dup = aggregate_ci_lanes(plan, lanes_dup, expected_commit="deadbeef")
        self.assertFalse(dup["passed"])
        self.assertTrue(any("unexpected or duplicate" in e for e in dup["errors"]))

        # Unapproved skip
        lanes_skip = _sample_lanes()
        lanes_skip[1]["results"][2]["status"] = "skipped"
        unapproved = aggregate_ci_lanes(plan, lanes_skip, expected_commit="deadbeef")
        self.assertFalse(unapproved["passed"])
        self.assertTrue(any("unapproved skip" in e for e in unapproved["errors"]))

        # Failed test on lane 1
        lanes_fail = _sample_lanes()
        lanes_fail[1]["results"][1]["status"] = "fresh_fail"
        failed = aggregate_ci_lanes(plan, lanes_fail, expected_commit="deadbeef")
        self.assertFalse(failed["passed"])
        self.assertEqual(failed["totals"]["fresh_fail"], 1)


if __name__ == "__main__":
    unittest.main()
