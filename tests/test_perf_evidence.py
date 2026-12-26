"""Unit tests for scripts/perf_evidence.py (Appendix B validator, P00.4 stats, guards)."""

from __future__ import annotations

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "perf_evidence.py"
sys.path.insert(0, str(ROOT / "scripts"))
import perf_evidence  # noqa: E402


def make_valid_doc(status: str = "ok", n_pairs: int = 4) -> dict:
    samples = []
    for i in range(n_pairs):
        samples.append({
            "pair_id": i,
            "session": "s1" if i % 2 == 0 else "s2",
            "order": "AB" if i % 2 == 0 else "BA",
            "baseline": {
                "duration_ms": 100.0 + i,
                "input_digest": "deadbeef",
                "flags": ["--release"],
            },
            "candidate": {
                "duration_ms": 95.0 + i,
                "input_digest": "deadbeef",
                "flags": ["--release"],
            },
        })
    return {
        "schema": "agni-performance-evidence/1",
        "phase": "P00",
        "experiment": "P00.4-baseline-aa",
        "status": status,
        "baseline": {"commit": "abc1234", "binary_digest": "sha256:base"},
        "candidate": {"commit": "def5678", "binary_digest": "sha256:cand"},
        "host": {"os": "windows", "cpu": "AMD Ryzen 9"},
        "fixture": {"id": "classic-10k", "input_digest": "sha256:input"},
        "configuration": {"samples": n_pairs, "warmup": 2},
        "samples": samples,
        "excluded_pairs": [],
        "verification": {"clean_reference": True},
        "summary": {},
        "evidence": [],
        "decision": {"outcome": "keep"},
    }


class SchemaValidationTests(unittest.TestCase):
    def test_valid_ok_document(self) -> None:
        self.assertEqual(perf_evidence.validate_evidence(make_valid_doc()), [])

    def test_non_dict_document_rejected(self) -> None:
        errs = perf_evidence.validate_evidence(["not", "an", "object"])
        self.assertTrue(errs)

    def test_wrong_schema_rejected(self) -> None:
        doc = make_valid_doc()
        doc["schema"] = "agni-performance-evidence/99"
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("schema" in e for e in errs))

    def test_missing_each_required_top_level_field(self) -> None:
        for field in perf_evidence.REQUIRED_TOP_LEVEL:
            with self.subTest(field=field):
                doc = make_valid_doc()
                del doc[field]
                errs = perf_evidence.validate_evidence(doc)
                self.assertTrue(any(field in e for e in errs), f"missing error for {field}: {errs}")

    def test_status_values(self) -> None:
        for status in ("unrun", "ok", "failed", "inconclusive", "blocked"):
            with self.subTest(status=status):
                doc = make_valid_doc(status=status)
                self.assertEqual(perf_evidence.validate_evidence(doc), [])
        doc = make_valid_doc()
        doc["status"] = "pending"
        self.assertTrue(any("status" in e for e in perf_evidence.validate_evidence(doc)))

    def test_ok_requires_metadata_fields(self) -> None:
        cases = [
            ("baseline", "commit"),
            ("baseline", "binary_digest"),
            ("candidate", "commit"),
            ("candidate", "binary_digest"),
            ("host", "os"),
            ("host", "cpu"),
            ("fixture", "input_digest"),
            ("verification", "clean_reference"),
        ]
        for section, key in cases:
            for bad in (None, ""):
                with self.subTest(section=section, key=key, bad=bad):
                    doc = make_valid_doc(status="ok")
                    doc[section][key] = bad
                    errs = perf_evidence.validate_evidence(doc)
                    self.assertTrue(any(f"{section}.{key}" in e for e in errs), errs)

        doc = make_valid_doc(status="ok")
        doc["verification"]["clean_reference"] = False
        self.assertTrue(any("clean_reference" in e for e in perf_evidence.validate_evidence(doc)))

    def test_unrun_allows_null_metadata_and_empty_samples(self) -> None:
        doc = make_valid_doc(status="unrun", n_pairs=0)
        doc["baseline"]["commit"] = None
        doc["baseline"]["binary_digest"] = None
        doc["candidate"]["commit"] = None
        doc["candidate"]["binary_digest"] = None
        doc["host"]["os"] = None
        doc["host"]["cpu"] = None
        doc["fixture"]["input_digest"] = None
        doc["verification"]["clean_reference"] = None
        self.assertEqual(perf_evidence.validate_evidence(doc), [])

    def test_ok_rejects_empty_samples(self) -> None:
        doc = make_valid_doc(status="ok", n_pairs=0)
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("non-empty samples" in e for e in errs), errs)

    def test_ok_rejects_all_pairs_excluded(self) -> None:
        doc = make_valid_doc(status="ok", n_pairs=2)
        doc["excluded_pairs"] = [
            {"pair_id": 0, "reason": "thermal spike"},
            {"pair_id": 1, "reason": "background update"},
        ]
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("at least one valid complete pair" in e for e in errs), errs)

    def test_pair_form_missing_arm_rejected(self) -> None:
        doc = make_valid_doc()
        del doc["samples"][0]["candidate"]
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("missing candidate" in e for e in errs), errs)

    def test_long_form_paired_samples_and_missing_arm(self) -> None:
        doc = make_valid_doc(n_pairs=0)
        doc["samples"] = [
            {"pair_id": "p1", "arm": "baseline", "duration_ms": 10.0, "input_digest": "x", "flags": []},
            {"pair_id": "p1", "arm": "candidate", "duration_ms": 9.0, "input_digest": "x", "flags": []},
            {"pair_id": "p2", "arm": "baseline", "duration_ms": 11.0, "input_digest": "x", "flags": []},
        ]
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("p2" in e and "candidate" in e for e in errs), errs)

        doc["samples"].append({"pair_id": "p2", "arm": "candidate", "duration_ms": 10.0, "input_digest": "x", "flags": []})
        self.assertEqual(perf_evidence.validate_evidence(doc), [])

    def test_non_positive_null_nan_and_bool_durations_rejected(self) -> None:
        for bad in (0, -5.0, None, float("nan"), float("inf"), True):
            with self.subTest(bad=bad):
                doc = make_valid_doc()
                doc["samples"][1]["candidate"]["duration_ms"] = bad
                errs = perf_evidence.validate_evidence(doc)
                self.assertTrue(errs, f"expected error for duration {bad!r}")

    def test_mismatched_inputs_and_flags_rejected(self) -> None:
        doc = make_valid_doc()
        doc["samples"][0]["candidate"]["input_digest"] = "cafebabe"
        errs = perf_evidence.validate_evidence(doc)
        self.assertTrue(any("mismatched inputs" in e for e in errs), errs)

        doc2 = make_valid_doc()
        doc2["samples"][0]["candidate"]["flags"] = ["--debug"]
        errs2 = perf_evidence.validate_evidence(doc2)
        self.assertTrue(any("mismatched flags" in e for e in errs2), errs2)

        doc3 = make_valid_doc()
        del doc3["samples"][0]["candidate"]["flags"]
        errs3 = perf_evidence.validate_evidence(doc3)
        self.assertTrue(any("flags missing on one arm" in e for e in errs3), errs3)

    def test_excluded_pairs_require_explicit_reason_and_skip_partial_pair(self) -> None:
        doc = make_valid_doc()
        doc["samples"][0]["candidate"]["duration_ms"] = None
        doc["excluded_pairs"] = [{"pair_id": 0, "reason": "host contention spike"}]
        self.assertEqual(perf_evidence.validate_evidence(doc), [])

        for bad_reason in (None, "", "   "):
            with self.subTest(bad_reason=bad_reason):
                doc2 = copy.deepcopy(doc)
                doc2["excluded_pairs"] = [{"pair_id": 0, "reason": bad_reason}]
                errs = perf_evidence.validate_evidence(doc2)
                self.assertTrue(any("exclusion reason" in e for e in errs), errs)


class StatsEngineTests(unittest.TestCase):
    def test_geometric_mean_valid_and_invalid(self) -> None:
        self.assertAlmostEqual(perf_evidence.geometric_mean([1.0, 4.0]), 2.0, places=12)
        self.assertAlmostEqual(perf_evidence.geometric_mean([0.5, 2.0]), 1.0, places=12)
        self.assertAlmostEqual(perf_evidence.geometric_mean([1.0, 1.0, 8.0]), 2.0, places=12)

        for bad in ([], [0.0, 1.0], [-1.0, 2.0], [None, 1.0], [float("nan")], [float("inf")], [True]):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    perf_evidence.geometric_mean(bad)  # type: ignore[arg-type]

    def test_summary_metrics_median_iqr_and_reduction(self) -> None:
        samples = [
            {"pair_id": 0, "session": "s1", "order": "AB", "baseline_ms": 100.0, "candidate_ms": 90.0},
            {"pair_id": 1, "session": "s1", "order": "BA", "baseline_ms": 102.0, "candidate_ms": 91.8},
            {"pair_id": 2, "session": "s2", "order": "AB", "baseline_ms": 104.0, "candidate_ms": 93.6},
            {"pair_id": 3, "session": "s2", "order": "BA", "baseline_ms": 106.0, "candidate_ms": 95.4},
        ]
        summary = perf_evidence.summarize_pairs(samples, seed=1337, resamples=500)
        self.assertEqual(summary["n_pairs"], 4)
        self.assertAlmostEqual(summary["median_ratio"], 0.9, places=12)
        self.assertAlmostEqual(summary["reduction_pct"], 10.0, places=12)
        self.assertAlmostEqual(summary["median_abs_diff_ms"], -10.3, places=12)
        self.assertAlmostEqual(summary["baseline"]["median_ms"], 103.0, places=12)
        self.assertAlmostEqual(summary["baseline"]["q1_ms"], 101.5, places=12)
        self.assertAlmostEqual(summary["baseline"]["q3_ms"], 104.5, places=12)
        self.assertAlmostEqual(summary["baseline"]["iqr_ms"], 3.0, places=12)
        self.assertEqual(summary["bootstrap_ci_95"], [summary["bootstrap_ci_95"][0], summary["bootstrap_ci_95"][1]])
        self.assertAlmostEqual(summary["bootstrap_ci_95"][0], 0.9, places=12)
        self.assertAlmostEqual(summary["bootstrap_ci_95"][1], 0.9, places=12)

    def test_p95_nearest_rank_and_60_sample_threshold(self) -> None:
        # 59 samples: exploratory, nearest-rank ceil(0.95 * 59) = 57 -> value 57.0
        s59 = [
            {"pair_id": i, "session": "s1", "order": "AB", "baseline_ms": float(i + 1), "candidate_ms": float(i + 1)}
            for i in range(59)
        ]
        res59 = perf_evidence.summarize_pairs(s59, seed=1337, resamples=200)
        self.assertFalse(res59["p95_qualified"])
        self.assertEqual(res59["p95_status"], "exploratory")
        self.assertEqual(res59["baseline_p95_ms"], 57.0)
        self.assertEqual(res59["baseline"]["range_ms"], [1.0, 59.0])
        self.assertIn("exploratory_range_ms", res59)

        # 60 samples: qualified, nearest-rank ceil(0.95 * 60) = 57 -> value 57.0
        s60 = [
            {"pair_id": i, "session": "s1", "order": "AB", "baseline_ms": float(i + 1), "candidate_ms": float(i + 1)}
            for i in range(60)
        ]
        res60 = perf_evidence.summarize_pairs(s60, seed=1337, resamples=200)
        self.assertTrue(res60["p95_qualified"])
        self.assertEqual(res60["p95_status"], "qualified")
        self.assertEqual(res60["baseline_p95_ms"], 57.0)
        self.assertNotIn("exploratory_range_ms", res60)

    def test_bootstrap_determinism_and_seed_sensitivity(self) -> None:
        samples = [
            {
                "pair_id": i,
                "session": "s1" if i < 10 else "s2",
                "order": "AB" if i % 2 == 0 else "BA",
                "baseline_ms": 100.0,
                "candidate_ms": 90.0 + (i * 1.5),
            }
            for i in range(20)
        ]
        a = perf_evidence.summarize_pairs(samples, seed=1337, resamples=2000)
        b = perf_evidence.summarize_pairs(samples, seed=1337, resamples=2000)
        self.assertEqual(a["bootstrap_ci_95"], b["bootstrap_ci_95"])
        self.assertLessEqual(a["bootstrap_ci_95"][0], a["median_ratio"])
        self.assertGreaterEqual(a["bootstrap_ci_95"][1], a["median_ratio"])
        self.assertEqual(a["stratification"]["strata_count"], 4)

    def test_cluster_resampling_preserves_clusters(self) -> None:
        # 6 clusters of 10 pairs each (60 total): high between-cluster spread, zero within-cluster spread.
        # Each cluster spans both AB and BA orders so we also verify clusters are never split across strata.
        cluster_ratios = [0.7, 0.8, 0.9, 1.1, 1.2, 1.3]
        samples = []
        pid = 0
        for cid_idx, ratio in enumerate(cluster_ratios):
            for j in range(10):
                samples.append({
                    "pair_id": pid,
                    "session": "s1",
                    "order": "AB" if j % 2 == 0 else "BA",
                    "cluster_id": f"c{cid_idx}",
                    "baseline_ms": 100.0,
                    "candidate_ms": 100.0 * ratio,
                })
                pid += 1

        clustered = perf_evidence.summarize_pairs(samples, seed=42, resamples=2000)
        self.assertTrue(clustered["stratification"]["has_explicit_clusters"])
        self.assertEqual(clustered["stratification"]["cluster_count"], 6)
        self.assertEqual(clustered["stratification"]["strata_count"], 1)

        # Unclustered version resamples 60 independent pairs stratified across AB/BA, producing a strictly
        # narrower 95% CI on the median ratio than whole-cluster resampling (effective n = 6 vs 60).
        unclustered_samples = [{k: v for k, v in row.items() if k != "cluster_id"} for row in samples]
        unclustered = perf_evidence.summarize_pairs(unclustered_samples, seed=42, resamples=2000)
        self.assertFalse(unclustered["stratification"]["has_explicit_clusters"])
        self.assertEqual(unclustered["stratification"]["cluster_count"], 60)
        self.assertEqual(unclustered["stratification"]["strata_count"], 2)
        clustered_width = clustered["bootstrap_ci_95"][1] - clustered["bootstrap_ci_95"][0]
        unclustered_width = unclustered["bootstrap_ci_95"][1] - unclustered["bootstrap_ci_95"][0]
        self.assertGreater(clustered_width, unclustered_width)
        self.assertGreaterEqual(clustered_width, 0.35)
        self.assertLessEqual(unclustered_width, 0.25)

    def test_default_10000_resamples_deterministic(self) -> None:
        samples = [
            {
                "pair_id": i,
                "session": "s1",
                "order": "AB" if i % 2 == 0 else "BA",
                "baseline_ms": 100.0,
                "candidate_ms": 96.0 + (i % 5),
            }
            for i in range(15)
        ]
        r1 = perf_evidence.summarize_pairs(samples)
        r2 = perf_evidence.summarize_pairs(samples)
        self.assertEqual(r1["resamples"], 10000)
        self.assertEqual(r1["seed"], 1337)
        self.assertEqual(r1["bootstrap_ci_95"], r2["bootstrap_ci_95"])


class GuardRuleBoundaryTests(unittest.TestCase):
    def test_wall_median_boundaries(self) -> None:
        # Exactly 5% and >2ms -> PASS
        self.assertTrue(perf_evidence.evaluate_guards(wall={"median_ratio": 1.05, "median_delta_ms": 5.0})["passed"])
        # >5% and exactly 2ms -> PASS
        self.assertTrue(perf_evidence.evaluate_guards(wall={"median_ratio": 1.10, "median_delta_ms": 2.0})["passed"])
        # >5% and >2ms -> FAIL
        res = perf_evidence.evaluate_guards(wall={"median_ratio": 1.051, "median_delta_ms": 2.1})
        self.assertFalse(res["passed"])
        self.assertTrue(res["guards"]["wall"]["violations"])

    def test_wall_p95_boundaries_and_qualification(self) -> None:
        # Unqualified p95 regression MUST NOT flag
        res_unq = perf_evidence.evaluate_guards(
            wall={
                "p95_qualified": False,
                "baseline_p95_ms": 100.0,
                "candidate_p95_ms": 150.0,
            }
        )
        self.assertTrue(res_unq["passed"])

        # Qualified exactly 10% -> PASS
        res_eq10 = perf_evidence.evaluate_guards(
            wall={"p95_qualified": True, "baseline_p95_ms": 100.0, "candidate_p95_ms": 110.0}
        )
        self.assertTrue(res_eq10["passed"])

        # Qualified >10% but exactly 5ms -> PASS (40 -> 45 is +12.5%, +5.0ms)
        res_eq5 = perf_evidence.evaluate_guards(
            wall={"p95_qualified": True, "baseline_p95_ms": 40.0, "candidate_p95_ms": 45.0}
        )
        self.assertTrue(res_eq5["passed"])

        # Qualified >10% AND >5ms -> FAIL
        res_fail = perf_evidence.evaluate_guards(
            wall={"p95_qualified": True, "baseline_p95_ms": 40.0, "candidate_p95_ms": 45.1}
        )
        self.assertFalse(res_fail["passed"])

    def test_cpu_gate_boundaries(self) -> None:
        # ratio == 1.05 and delta >= 5ms -> PASS
        self.assertTrue(perf_evidence.evaluate_guards(cpu={"ratio": 1.05, "median_delta_ms": 10.0})["passed"])
        # ratio > 1.05 and delta < 5ms -> PASS
        self.assertTrue(perf_evidence.evaluate_guards(cpu={"ratio": 1.06, "median_delta_ms": 4.99})["passed"])
        # ratio > 1.05 and delta == 5ms -> FAIL (>= 5ms)
        self.assertFalse(perf_evidence.evaluate_guards(cpu={"ratio": 1.051, "median_delta_ms": 5.0})["passed"])

    def test_codegen_guard_boundaries(self) -> None:
        # All exact boundaries -> PASS
        res_ok = perf_evidence.evaluate_guards(
            codegen={
                "case_ratios": [1.03, 0.99, 1.01],
                "text_ratio": 1.03,
                "total_artifact_ratio": 1.05,
            }
        )
        self.assertTrue(res_ok["passed"], res_ok)

        # Single case > 1.03 -> FAIL
        res_case = perf_evidence.evaluate_guards(codegen={"case_ratios": [1.031, 0.95, 0.95]})
        self.assertFalse(res_case["passed"])
        self.assertTrue(any("case" in v for v in res_case["regressions"]))

        # Geomean > 1.01 with all cases <= 1.03 -> FAIL
        res_gm = perf_evidence.evaluate_guards(codegen={"case_ratios": [1.011, 1.011, 1.011]})
        self.assertFalse(res_gm["passed"])
        self.assertTrue(any("geomean" in v for v in res_gm["regressions"]))

        # Text > 1.03 -> FAIL
        self.assertFalse(
            perf_evidence.evaluate_guards(
                codegen={"baseline_text_bytes": 1000, "candidate_text_bytes": 1031}
            )["passed"]
        )
        # Total artifact > 1.05 -> FAIL
        self.assertFalse(
            perf_evidence.evaluate_guards(
                codegen={"baseline_total_bytes": 1000, "candidate_total_bytes": 1051}
            )["passed"]
        )

    def test_memory_guard_boundaries(self) -> None:
        # Exact boundaries -> PASS
        res_ok = perf_evidence.evaluate_guards(
            memory={"peak_active_ratio": 1.10, "steady_retained_ratio": 1.05}
        )
        self.assertTrue(res_ok["passed"])

        # Peak > 10% -> FAIL
        self.assertFalse(perf_evidence.evaluate_guards(memory={"peak_active_ratio": 1.101})["passed"])

        # Steady > 5% outside budget (default) -> FAIL
        self.assertFalse(perf_evidence.evaluate_guards(memory={"steady_retained_ratio": 1.051})["passed"])

        # Steady > 5% within explicit budget -> PASS
        res_budget_ok = perf_evidence.evaluate_guards(
            memory={
                "baseline_steady_retained_bytes": 1000,
                "candidate_steady_retained_bytes": 1080,
                "steady_retained_budget_bytes": 1100,
            }
        )
        self.assertTrue(res_budget_ok["passed"])

        # Steady > 5% exceeding explicit budget -> FAIL
        res_budget_fail = perf_evidence.evaluate_guards(
            memory={
                "baseline_steady_retained_bytes": 1000,
                "candidate_steady_retained_bytes": 1101,
                "steady_retained_budget_bytes": 1100,
            }
        )
        self.assertFalse(res_budget_fail["passed"])


class CliTests(unittest.TestCase):
    def test_cli_validate_and_summarize(self) -> None:
        doc = make_valid_doc(n_pairs=6)
        with tempfile.TemporaryDirectory() as td:
            valid_path = Path(td) / "valid.json"
            valid_path.write_text(json.dumps(doc), encoding="utf-8")

            r_val = subprocess.run(
                [sys.executable, "-I", str(SCRIPT), "validate", str(valid_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_val.returncode, 0, r_val.stderr + r_val.stdout)
            self.assertTrue(json.loads(r_val.stdout)["valid"])

            r_sum = subprocess.run(
                [sys.executable, "-I", str(SCRIPT), "summarize", str(valid_path), "--resamples", "200"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_sum.returncode, 0, r_sum.stderr + r_sum.stdout)
            payload = json.loads(r_sum.stdout)
            self.assertEqual(payload["n_pairs"], 6)
            self.assertFalse(payload["p95_qualified"])
            self.assertEqual(payload["validation_errors"], [])

            bad_doc = copy.deepcopy(doc)
            bad_doc["status"] = "ok"
            bad_doc["baseline"]["commit"] = None
            bad_path = Path(td) / "bad.json"
            bad_path.write_text(json.dumps(bad_doc), encoding="utf-8")
            r_bad = subprocess.run(
                [sys.executable, "-I", str(SCRIPT), "validate", str(bad_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_bad.returncode, 1)
            self.assertFalse(json.loads(r_bad.stdout)["valid"])


if __name__ == "__main__":
    unittest.main()
