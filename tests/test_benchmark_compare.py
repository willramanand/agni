#!/usr/bin/env python3
"""XC-057 verification suite for scripts/benchmark_compare.py (§13.3.6 boundaries)."""

from __future__ import annotations

import csv
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

import benchmark_compare as bc  # noqa: E402


def _record(
    *,
    arch: str = "aarch64",
    fixture_sha: str = "a" * 64,
    benchmarks: dict | None = None,
) -> dict:
    return {
        "schema_version": 1,
        "architecture": arch,
        "fixture_sha256": fixture_sha,
        "benchmarks": benchmarks if benchmarks is not None else {
            "B01": {"samples": [100.0] * 10, "unit": "ms", "budget_id": "B01"},
        },
    }


class BenchmarkCompareTests(unittest.TestCase):
    def test_01_b01_to_b15_budget_table_complete(self) -> None:
        expected = {f"B{i:02d}" for i in range(1, 16)}
        self.assertEqual(set(bc.BUDGET_RULES.keys()), expected)
        for bid, rule in bc.BUDGET_RULES.items():
            self.assertEqual(rule["id"], bid)
            self.assertGreater(rule["upper_bound"], 1.0)
            self.assertLess(rule["lower_bound"], 1.0)
            self.assertGreaterEqual(rule["min_pairs"], 1)

    def test_02_nearest_rank_p95_and_bootstrap_determinism(self) -> None:
        self.assertEqual(bc.nearest_rank_p95([float(x) for x in range(1, 101)]), 95.0)
        self.assertEqual(bc.nearest_rank_p95([float(x) for x in range(1, 21)]), 19.0)
        self.assertEqual(bc.nearest_rank_p95([float(x) for x in range(1, 22)]), 20.0)
        ratios = [0.98, 1.01, 1.00, 1.02, 0.99, 1.03, 1.00, 0.97, 1.01, 1.02]
        ci_a = bc.bootstrap_median_ci95(ratios, resamples=10_000, seed=42)
        ci_b = bc.bootstrap_median_ci95(ratios, resamples=10_000, seed=42)
        self.assertEqual(ci_a, ci_b)
        self.assertLessEqual(ci_a[0], ci_a[1])

    def test_03_synthetic_slowdown_fails(self) -> None:
        base = _record(benchmarks={"B01": {"samples": [100.0, 101.0, 99.0, 100.5, 99.5] * 2, "budget_id": "B01"}})
        cand = _record(benchmarks={"B01": {"samples": [125.0, 126.0, 124.0, 125.5, 124.5] * 2, "budget_id": "B01"}})
        report = bc.compare_records(base, cand, resamples=10_000, seed=20261230)
        self.assertEqual(report["overall_verdict"], "fail")
        row = report["results"][0]
        self.assertEqual(row["verdict"], "fail")
        self.assertGreater(row["ci95_low"], row["upper_bound"])
        self.assertAlmostEqual(row["paired_slowdown_median"], 1.25, places=2)

    def test_04_passing_and_improvement_detected(self) -> None:
        base = _record(benchmarks={"B10": {"samples": [100.0, 100.0, 100.0, 100.0, 100.0] * 2, "budget_id": "B10"}})
        cand_same = _record(benchmarks={"B10": {"samples": [100.0, 101.0, 99.0, 100.0, 100.0] * 2, "budget_id": "B10"}})
        report_same = bc.compare_records(base, cand_same, resamples=10_000, seed=7)
        self.assertEqual(report_same["overall_verdict"], "pass")
        self.assertFalse(report_same["results"][0]["improvement_detected"])

        cand_fast = _record(benchmarks={"B10": {"samples": [85.0, 86.0, 84.0, 85.0, 85.5] * 2, "budget_id": "B10"}})
        report_fast = bc.compare_records(base, cand_fast, resamples=10_000, seed=7)
        self.assertEqual(report_fast["overall_verdict"], "pass")
        self.assertTrue(report_fast["results"][0]["improvement_detected"])
        self.assertLess(report_fast["results"][0]["ci95_high"], report_fast["results"][0]["lower_bound"])

    def test_05_high_variance_inconclusive(self) -> None:
        base = _record(benchmarks={"B03": {"samples": [100.0] * 10, "budget_id": "B03"}})
        # Alternating fast/slow samples yield a 95% CI straddling upper_bound=1.03.
        cand = _record(benchmarks={"B03": {"samples": [90.0, 120.0] * 5, "budget_id": "B03"}})
        report = bc.compare_records(base, cand, resamples=10_000, seed=123)
        self.assertEqual(report["overall_verdict"], "inconclusive")
        row = report["results"][0]
        self.assertEqual(row["verdict"], "inconclusive")
        self.assertLessEqual(row["ci95_low"], row["upper_bound"])
        self.assertGreater(row["ci95_high"], row["upper_bound"])

    def test_06_missing_baseline_rejected(self) -> None:
        with self.assertRaises(bc.ComparisonError) as ctx:
            bc.compare_records(None, _record())
        self.assertEqual(ctx.exception.code, "missing_baseline")

        base = _record(benchmarks={"B01": {"samples": [100.0] * 5}})
        cand = _record(benchmarks={"B02": {"samples": [100.0] * 5}})
        with self.assertRaises(bc.ComparisonError) as ctx2:
            bc.compare_records(base, cand)
        self.assertEqual(ctx2.exception.code, "missing_baseline")

        with tempfile.TemporaryDirectory() as td:
            cpath = Path(td) / "candidate.json"
            cpath.write_text(json.dumps(cand), encoding="utf-8")
            rc = bc.main(["--baseline", str(Path(td) / "nope.json"), "--candidate", str(cpath)])
            self.assertEqual(rc, 3)

    def test_07_wrong_architecture_rejected(self) -> None:
        with self.assertRaises(bc.ComparisonError) as ctx:
            bc.compare_records(_record(arch="x86_64"), _record(arch="aarch64"))
        self.assertEqual(ctx.exception.code, "wrong_architecture")

        # Per-benchmark architecture mismatch must also fail closed.
        b = _record(arch="aarch64", benchmarks={"B01": {"samples": [10.0] * 5, "architecture": "x86_64"}})
        c = _record(arch="aarch64", benchmarks={"B01": {"samples": [10.0] * 5, "architecture": "aarch64"}})
        with self.assertRaises(bc.ComparisonError) as ctx2:
            bc.compare_records(b, c)
        self.assertEqual(ctx2.exception.code, "wrong_architecture")

        # Equivalent aliases normalize cleanly (arm64 == aarch64, amd64 == x86_64).
        report = bc.compare_records(_record(arch="arm64"), _record(arch="aarch64"), resamples=500)
        self.assertEqual(report["overall_verdict"], "pass")

    def test_08_changed_fixture_hash_rejected(self) -> None:
        with self.assertRaises(bc.ComparisonError) as ctx:
            bc.compare_records(_record(fixture_sha="1" * 64), _record(fixture_sha="2" * 64))
        self.assertEqual(ctx.exception.code, "changed_fixture_hash")

        b = _record(benchmarks={"B01": {"samples": [10.0] * 5, "fixture_sha256": "1" * 64}})
        c = _record(benchmarks={"B01": {"samples": [10.0] * 5, "fixture_sha256": "9" * 64}})
        with self.assertRaises(bc.ComparisonError) as ctx2:
            bc.compare_records(b, c)
        self.assertEqual(ctx2.exception.code, "changed_fixture_hash")

    def test_09_zero_and_negative_time_rejected(self) -> None:
        for bad_val in (0, 0.0, -1.0, -0.001):
            with self.subTest(bad_val=bad_val):
                with self.assertRaises(bc.ComparisonError) as ctx_b:
                    bc.compare_records(_record(benchmarks={"B01": {"samples": [bad_val, 1.0]}}), _record(benchmarks={"B01": {"samples": [1.0, 1.0]}}))
                self.assertEqual(ctx_b.exception.code, "zero_or_negative_time")
                with self.assertRaises(bc.ComparisonError) as ctx_c:
                    bc.compare_records(_record(benchmarks={"B01": {"samples": [1.0, 1.0]}}), _record(benchmarks={"B01": {"samples": [1.0, bad_val]}}))
                self.assertEqual(ctx_c.exception.code, "zero_or_negative_time")

    def test_10_malformed_samples_rejected(self) -> None:
        malformed_cases = [
            [],
            "100.0",
            [True, 1.0],
            [None, 1.0],
            ["10", 1.0],
            [float("nan"), 1.0],
            [float("inf"), 1.0],
            [float("-inf"), 1.0],
        ]
        for bad in malformed_cases:
            with self.subTest(bad=bad):
                with self.assertRaises(bc.ComparisonError) as ctx:
                    bc.compare_records(
                        _record(benchmarks={"B01": {"samples": [1.0, 1.0]}}),
                        _record(benchmarks={"B01": {"samples": bad}}),
                    )
                self.assertEqual(ctx.exception.code, "malformed_samples")

        # Mismatched pair count rejected.
        with self.assertRaises(bc.ComparisonError) as ctx_len:
            bc.compare_records(
                _record(benchmarks={"B01": {"samples": [1.0, 2.0, 3.0]}}),
                _record(benchmarks={"B01": {"samples": [1.0, 2.0]}}),
            )
        self.assertEqual(ctx_len.exception.code, "malformed_samples")

        # Invalid JSON file rejected with CLI exit code 3.
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "b.json"
            cp = Path(td) / "c.json"
            bp.write_text("{not valid json", encoding="utf-8")
            cp.write_text(json.dumps(_record()), encoding="utf-8")
            self.assertEqual(bc.main(["--baseline", str(bp), "--candidate", str(cp)]), 3)

    def test_11_export_bundle_writes_all_four_artifacts(self) -> None:
        base = _record(benchmarks={
            "B01": {"samples": [100.0, 102.0, 99.0, 101.0, 100.0], "unit": "ms", "budget_id": "B01"},
            "B14": {"samples": [4096.0], "unit": "bytes", "budget_id": "B14"},
        })
        cand = _record(benchmarks={
            "B01": {"samples": [101.0, 102.0, 100.0, 101.0, 101.0], "unit": "ms", "budget_id": "B01"},
            "B14": {"samples": [4100.0], "unit": "bytes", "budget_id": "B14"},
        })
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "exported"
            bp = Path(td) / "in_b.json"
            cp = Path(td) / "in_c.json"
            bp.write_text(json.dumps(base), encoding="utf-8")
            cp.write_text(json.dumps(cand), encoding="utf-8")
            rc = bc.main(["--baseline", str(bp), "--candidate", str(cp), "--out-dir", str(out), "--resamples", "10000", "--seed", "99"])
            self.assertEqual(rc, 0)
            for fname in ("baseline.json", "candidate.json", "samples.csv", "comparison.json"):
                self.assertTrue((out / fname).is_file(), fname)
            comp = json.loads((out / "comparison.json").read_text(encoding="utf-8"))
            self.assertEqual(comp["overall_verdict"], "pass")
            self.assertEqual(comp["summary"]["total"], 2)
            self.assertNotIn("_samples_rows", comp)
            with (out / "samples.csv").open("r", encoding="utf-8", newline="") as fh:
                rows = list(csv.DictReader(fh))
            self.assertEqual(len(rows), 6)
            self.assertEqual({r["budget_id"] for r in rows}, {"B01", "B14"})

    def test_12_absolute_allowance_applies_larger_of_percent_or_abs(self) -> None:
        # B07: max(10%, 15ms). On 20ms baseline, +11ms is 1.55x (>1.10) but within +15ms (1.75x).
        base = _record(benchmarks={"B07": {"samples": [20.0] * 10, "unit": "ms", "budget_id": "B07"}})
        cand_ok = _record(benchmarks={"B07": {"samples": [31.0] * 10, "unit": "ms", "budget_id": "B07"}})
        rep_ok = bc.compare_records(base, cand_ok, resamples=1000, seed=11)
        self.assertEqual(rep_ok["overall_verdict"], "pass")
        self.assertAlmostEqual(rep_ok["results"][0]["effective_upper_bound"], 1.75, places=6)
        self.assertAlmostEqual(rep_ok["results"][0]["median_delta"], 11.0, places=6)

        cand_bad = _record(benchmarks={"B07": {"samples": [37.0] * 10, "unit": "ms", "budget_id": "B07"}})
        rep_bad = bc.compare_records(base, cand_bad, resamples=1000, seed=11)
        self.assertEqual(rep_bad["overall_verdict"], "fail")


if __name__ == "__main__":
    unittest.main()
