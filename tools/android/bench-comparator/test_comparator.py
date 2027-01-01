"""Mandatory self-test suite for Agni Android Benchmark Comparator (QA-05).

Proves comparator behavior on:
  1. Identical samples (pass, ratio 1.0, CI [1.0, 1.0])
  2. Known injected delay (fail, CI low > upper bound)
  3. Missing baseline (pending, exit code 4)
  4. Mismatched CPU family (error/reject, exit code 3, cpu_family_mismatch)
  5. Negative or zero values (error/reject, exit code 3, non_positive_sample / negative_count)
  6. Malformed input (error/reject, exit code 3, malformed_input)
  7. High-noise inconclusive case (inconclusive, exit code 2, CI straddles upper bound)
  8. CSV ingestion parity, geometric mean (B08 + >1.30 flagging + NEON), structural count gates,
     and full coverage of ALL 22 budgets (B01-B22) plus bootstrap determinism.
"""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

# Allow running both as `python -m unittest` and direct script
_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR.parent) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR.parent))

# Support dash directory via importlib if needed
import importlib.util

def _load_pkg():
    pkg_name = "bench_comparator"
    if pkg_name in sys.modules:
        return sys.modules[pkg_name]
    spec = importlib.util.spec_from_file_location(
        pkg_name,
        _THIS_DIR / "__init__.py",
        submodule_search_locations=[str(_THIS_DIR)],
    )
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[pkg_name] = mod
    spec.loader.exec_module(mod)
    return mod

_load_pkg()
from bench_comparator import budgets as bc_budgets  # type: ignore[import-not-found]
from bench_comparator import cli as bc_cli  # type: ignore[import-not-found]
from bench_comparator import comparator as bc_cmp  # type: ignore[import-not-found]


def _base_meta(cpu_family: str = "x86_64-zen4", arch: str = "x86_64", fixture: str = "sha256:abc123") -> dict:
    return {
        "architecture": arch,
        "cpu_family": cpu_family,
        "fixture_sha256": fixture,
        "revision": "c010017ad7a1",
    }


class BenchmarkComparatorSelfTests(unittest.TestCase):
    def test_01_identical_samples_pass(self) -> None:
        samples = [100.0, 101.0, 99.5, 100.2, 100.8, 99.9, 100.1, 100.4, 99.7, 100.0]
        base = {**_base_meta(), "benchmarks": {"B01-check-10k": {"budget_id": "B01", "samples": samples}}}
        cand = {**_base_meta(), "benchmarks": {"B01-check-10k": {"budget_id": "B01", "samples": list(samples)}}}
        report = bc_cmp.compare_records(base, cand, resamples=10_000, seed=42)
        self.assertEqual(report["overall_verdict"], "pass")
        r = report["results"][0]
        self.assertAlmostEqual(r["paired_ratio_p50"], 1.0, places=9)
        self.assertAlmostEqual(r["ci95_low"], 1.0, places=9)
        self.assertAlmostEqual(r["ci95_high"], 1.0, places=9)
        self.assertAlmostEqual(r["geometric_mean"], 1.0, places=9)

    def test_02_known_injected_delay_fails(self) -> None:
        base_s = [100.0, 100.5, 99.5, 100.2, 99.8, 100.1, 99.9, 100.3, 99.7, 100.0]
        cand_s = [v * 1.15 for v in base_s]  # +15% injected slowdown (B01 cap is 2%)
        base = {**_base_meta(), "benchmarks": {"B01-check-10k": {"budget_id": "B01", "samples": base_s}}}
        cand = {**_base_meta(), "benchmarks": {"B01-check-10k": {"budget_id": "B01", "samples": cand_s}}}
        report = bc_cmp.compare_records(base, cand, resamples=10_000, seed=42)
        self.assertEqual(report["overall_verdict"], "fail")
        r = report["results"][0]
        self.assertEqual(r["verdict"], "fail")
        self.assertGreater(r["ci95_low"], r["effective_upper_bound"])

    def test_03_missing_baseline_is_pending(self) -> None:
        cand = {
            **_base_meta(),
            "benchmarks": {"B01-check-10k": {"budget_id": "B01", "samples": [100.0, 101.0, 99.0, 100.5, 99.5]}},
        }
        # None baseline
        report = bc_cmp.compare_records(None, cand, resamples=10_000, seed=42)
        self.assertEqual(report["overall_verdict"], "pending")
        self.assertEqual(report["results"][0]["verdict"], "pending")
        self.assertIn("missing_baseline", report["results"][0]["reason"])

        # Missing entry inside baseline
        base_partial = {
            **_base_meta(),
            "benchmarks": {"B03-other": {"budget_id": "B03", "samples": [50.0, 51.0, 49.0, 50.2, 49.8]}},
        }
        report2 = bc_cmp.compare_records(base_partial, cand, resamples=10_000, seed=42)
        self.assertEqual(report2["overall_verdict"], "pending")
        self.assertEqual(report2["results"][0]["verdict"], "pending")

        # CLI missing baseline file -> exit code 4
        with tempfile.TemporaryDirectory() as td:
            cand_path = Path(td) / "cand.json"
            cand_path.write_text(json.dumps(cand), encoding="utf-8")
            rc = bc_cli.main(["compare", "--baseline", str(Path(td) / "nonexistent.json"), "--candidate", str(cand_path)])
            self.assertEqual(rc, 4)

    def test_04_mismatched_cpu_family_rejected(self) -> None:
        base = {
            **_base_meta(cpu_family="AMD Ryzen 9 7950X Zen4"),
            "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0, 100.0, 100.0, 100.0, 100.0]}},
        }
        cand = {
            **_base_meta(cpu_family="Intel Core i9-14900K RaptorLake"),
            "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0, 100.0, 100.0, 100.0, 100.0]}},
        }
        with self.assertRaises(bc_cmp.ValidationError) as ctx:
            bc_cmp.compare_records(base, cand)
        self.assertEqual(ctx.exception.code, "cpu_family_mismatch")

        # CLI exits 3 on CPU family mismatch
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "b.json"
            cp = Path(td) / "c.json"
            bp.write_text(json.dumps(base), encoding="utf-8")
            cp.write_text(json.dumps(cand), encoding="utf-8")
            rc = bc_cli.main(["compare", "--baseline", str(bp), "--candidate", str(cp)])
            self.assertEqual(rc, 3)

    def test_05_negative_and_zero_values_rejected(self) -> None:
        for bad_val in (0.0, -0.001, -50.0):
            base = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0, 100.0, 100.0, 100.0, 100.0]}}}
            cand = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0, bad_val, 100.0, 100.0, 100.0]}}}
            with self.assertRaises(bc_cmp.ValidationError) as ctx:
                bc_cmp.compare_records(base, cand)
            self.assertEqual(ctx.exception.code, "non_positive_sample")

        # Negative structural count rejected
        cand_neg_cnt = {
            **_base_meta(),
            "benchmarks": {
                "B17": {
                    "budget_id": "B17",
                    "counts": {
                        "transitions_completed": 1000,
                        "process_restores_completed": 25,
                        "crashes": -1,
                        "anrs": 0,
                        "stale_callbacks": 0,
                        "lost_committed_state": 0,
                        "late_surface_accesses": 0,
                    },
                }
            },
        }
        with self.assertRaises(bc_cmp.ValidationError) as ctx2:
            bc_cmp.compare_records(None, cand_neg_cnt)
        self.assertEqual(ctx2.exception.code, "negative_count")

    def test_06_malformed_input_rejected(self) -> None:
        # Missing cpu_family
        with self.assertRaises(bc_cmp.ValidationError):
            bc_cmp.compare_records(None, {"architecture": "x86_64", "fixture_sha256": "abc", "benchmarks": {"B01": {"samples": [1.0]}}})
        # Non-numeric / bool / NaN / Inf
        for bad in ("oops", True, float("nan"), float("inf")):
            base = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0] * 5}}}
            cand = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0, bad, 100.0, 100.0, 100.0]}}}
            with self.assertRaises(bc_cmp.ValidationError) as ctx:
                bc_cmp.compare_records(base, cand)
            self.assertEqual(ctx.exception.code, "malformed_input")
        # Pair length mismatch
        base = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0] * 5}}}
        cand = {**_base_meta(), "benchmarks": {"B01": {"budget_id": "B01", "samples": [100.0] * 4}}}
        with self.assertRaises(bc_cmp.ValidationError) as ctx:
            bc_cmp.compare_records(base, cand)
        self.assertEqual(ctx.exception.code, "malformed_input")
        # Corrupt JSON file -> CLI exit code 3
        with tempfile.TemporaryDirectory() as td:
            bad_json = Path(td) / "corrupt.json"
            bad_json.write_text("{not-valid-json", encoding="utf-8")
            rc = bc_cli.main(["compare", "--candidate", str(bad_json)])
            self.assertEqual(rc, 3)

    def test_07_high_noise_inconclusive(self) -> None:
        # B01 upper bound = 1.02 (on 1000ms baseline so abs allowance 2ms = 1.002 < 1.02)
        # Paired ratios oscillating between 0.96 and 1.08 => median ~1.02, 95% CI straddles 1.02!
        base_s = [1000.0] * 10
        cand_s = [960.0, 970.0, 985.0, 1005.0, 1018.0, 1025.0, 1045.0, 1060.0, 1070.0, 1080.0]
        base = {**_base_meta(), "benchmarks": {"B01-noisy": {"budget_id": "B01", "samples": base_s}}}
        cand = {**_base_meta(), "benchmarks": {"B01-noisy": {"budget_id": "B01", "samples": cand_s}}}
        report = bc_cmp.compare_records(base, cand, resamples=10_000, seed=42)
        self.assertEqual(report["overall_verdict"], "inconclusive")
        r = report["results"][0]
        self.assertLessEqual(r["ci95_low"], r["effective_upper_bound"])
        self.assertGreater(r["ci95_high"], r["effective_upper_bound"])

        # CLI exits 2 on inconclusive
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "b.json"
            cp = Path(td) / "c.json"
            bp.write_text(json.dumps(base), encoding="utf-8")
            cp.write_text(json.dumps(cand), encoding="utf-8")
            rc = bc_cli.main(["compare", "--baseline", str(bp), "--candidate", str(cp)])
            self.assertEqual(rc, 2)

    def test_08_csv_ingestion_and_export_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            b_csv = tdp / "baseline.csv"
            c_csv = tdp / "candidate.csv"
            header = "benchmark_id,budget_id,pair_index,value,unit,cpu_family,architecture,fixture_sha256\n"
            b_rows = [f"B03-obj,B03,{i},{100.0 + i * 0.1},ms,x86_64-zen4,x86_64,sha256:fix1\n" for i in range(6)]
            c_rows = [f"B03-obj,B03,{i},{101.0 + i * 0.1},ms,x86_64-zen4,x86_64,sha256:fix1\n" for i in range(6)]
            b_csv.write_text(header + "".join(b_rows), encoding="utf-8")
            c_csv.write_text(header + "".join(c_rows), encoding="utf-8")
            out_dir = tdp / "out"
            rc = bc_cli.main(["compare", "--baseline", str(b_csv), "--candidate", str(c_csv), "--out-dir", str(out_dir)])
            self.assertEqual(rc, 0)
            self.assertTrue((out_dir / "comparison.json").is_file())
            self.assertTrue((out_dir / "samples.csv").is_file())
            self.assertTrue((out_dir / "comparison.md").is_file())
            comp = json.loads((out_dir / "comparison.json").read_text(encoding="utf-8"))
            self.assertEqual(comp["overall_verdict"], "pass")

    def test_09_determinism_10000_resamples(self) -> None:
        ratios = [0.99, 1.01, 1.03, 0.98, 1.02, 1.00, 1.04, 0.97, 1.01, 1.02]
        ci1 = bc_cmp.bootstrap_ci95(ratios, "p50", resamples=10_000, seed=12345)
        ci2 = bc_cmp.bootstrap_ci95(ratios, "p50", resamples=10_000, seed=12345)
        self.assertEqual(ci1, ci2)

    def test_10_all_22_budgets_defined_and_evaluable(self) -> None:
        expected_ids = [f"B{i:02d}" for i in range(1, 23)]
        self.assertEqual(sorted(bc_budgets.BUDGETS.keys()), expected_ids)

        base_benchmarks = {
            "B01": {"budget_id": "B01", "samples": [100.0] * 6},
            "B02": {"budget_id": "B02", "samples": [10.0] * 6},
            "B03": {"budget_id": "B03", "samples": [50.0] * 6},
            "B05": {"budget_id": "B05", "samples": [12.0] * 6},
            "B07": {"budget_id": "B07", "samples": [200.0] * 6},
            "B08": {
                "budget_id": "B08",
                "kernels": {
                    "scalar_arith": [10.0] * 5,
                    "alloc_mix": [20.0] * 5,
                    "neon_dot": [15.0] * 5,
                },
            },
            "B16": {"budget_id": "B16", "samples": [120.0] * 6},
            "B20": {"budget_id": "B20", "samples": [4_000_000.0]},
            "B21": {"budget_id": "B21", "samples": [40.0] * 6},
        }
        cand_benchmarks = {
            "B01": {"budget_id": "B01", "samples": [100.5] * 6},
            "B02": {
                "budget_id": "B02",
                "samples": [10.2] * 6,
                "counts": {"extra_processes": 0, "extra_cgus": 0, "extra_sdk_scans": 0, "llvm_loaded": 0},
            },
            "B03": {"budget_id": "B03", "samples": [51.0] * 6},
            "B04": {
                "budget_id": "B04",
                "samples": [1.5, 1.8, 2.0, 2.1, 2.2, 2.4],
                "counts": {"full_ndk_scans": 0, "external_discovery_processes": 0},
            },
            "B05": {
                "budget_id": "B05",
                "samples": [15.0] * 6,
                "counts": {
                    "cgu_count": 0, "c_compile_count": 0, "archive_count": 0,
                    "link_count": 0, "vendor_stage_count": 0, "uix_regen_count": 0,
                },
            },
            "B06": {"budget_id": "B06", "samples": [1800.0] * 6, "counts": {"other_abi_work_count": 0}},
            "B07": {"budget_id": "B07", "samples": [210.0] * 6},
            "B08": {
                "budget_id": "B08",
                "kernels": {
                    "scalar_arith": [10.5] * 5,
                    "alloc_mix": [21.0] * 5,
                    "neon_dot": [15.5] * 5,
                },
            },
            "B09": {"budget_id": "B09", "samples": [1.1, 1.2, 1.3, 1.4, 1.5, 1.6], "counts": {"retained_refs_per_call": 0}},
            "B10": {"budget_id": "B10", "samples": [0.4, 0.5, 0.55, 0.6, 0.62, 0.65], "counts": {"digest_mismatches": 0}},
            "B11": {
                "budget_id": "B11",
                "metrics": {
                    "cold_first_frame_ms": [320.0, 340.0, 350.0, 360.0, 370.0, 380.0],
                    "warm_return_ms": [90.0, 100.0, 110.0, 115.0, 120.0, 125.0],
                },
            },
            "B12": {
                "budget_id": "B12",
                "metrics": {
                    "cpu_submit_ms": [6.0, 6.5, 7.0, 7.2, 7.5, 7.8],
                    "gpu_ms": [5.0, 5.2, 5.5, 5.8, 6.0, 6.1],
                    "slots_served_pct": 99.6,
                },
            },
            "B13": {
                "budget_id": "B13",
                "metrics": {
                    "cpu_submit_ms": [4.0, 4.2, 4.5, 4.8, 5.0, 5.2],
                    "gpu_ms": [3.8, 4.0, 4.1, 4.3, 4.5, 4.6],
                    "slots_served_pct": 98.5,
                },
            },
            "B14": {
                "budget_id": "B14",
                "metrics": {
                    "touch_60hz_ms": [24.0, 26.0, 28.0, 30.0, 31.0, 32.0],
                    "touch_120hz_ms": [16.0, 17.0, 18.0, 19.0, 20.0, 21.0],
                    "ime_commit_ms": [20.0, 22.0, 24.0, 25.0, 26.0, 27.0],
                },
            },
            "B15": {
                "budget_id": "B15",
                "metrics": {"avg_cpu_core_pct": [0.1, 0.2, 0.15, 0.25, 0.18, 0.22]},
                "counts": {"clean_recurring_frames": 0, "post_detach_submissions": 0},
            },
            "B16": {
                "budget_id": "B16",
                "samples": [122.0] * 6,
                "counts": {
                    "leaked_sessions": 0, "leaked_window_refs": 0, "leaked_jni_refs": 0,
                    "leaked_observers": 0, "leaked_tasks": 0,
                },
            },
            "B17": {
                "budget_id": "B17",
                "counts": {
                    "transitions_completed": 1000, "process_restores_completed": 25,
                    "crashes": 0, "anrs": 0, "stale_callbacks": 0,
                    "lost_committed_state": 0, "late_surface_accesses": 0,
                },
            },
            "B18": {"budget_id": "B18", "samples": [8.0, 9.0, 10.0, 12.0, 14.0, 15.0], "counts": {"post_callback_renderer_accesses": 0}},
            "B19": {
                "budget_id": "B19",
                "counts": {"dataset_rows": 10000, "live_nodes_over_cap": 0, "doubled_dataset_doubled_nodes": 0},
            },
            "B20": {
                "budget_id": "B20",
                "samples": [4_100_000.0],
                "counts": {"debug_payload_count": 0, "duplicate_runtime_count": 0, "unselected_service_count": 0},
            },
            "B21": {"budget_id": "B21", "samples": [41.0] * 6},
            "B22": {
                "budget_id": "B22",
                "samples": [0.3, 0.4, 0.5, 0.6, 0.7, 0.8],
                "counts": {"duplicate_terminal_outcomes": 0, "outstanding_handles": 0},
            },
        }
        report = bc_cmp.compare_records(
            {**_base_meta(), "benchmarks": base_benchmarks},
            {**_base_meta(), "benchmarks": cand_benchmarks},
            resamples=10_000,
            seed=99,
        )
        self.assertEqual(report["summary"]["total"], 22)
        self.assertEqual(report["overall_verdict"], "pass", json.dumps(report["results"], indent=2))

    def test_11_structural_count_gate_failure_overrides_passing_latency(self) -> None:
        # B18 latency is tiny (5 ms <= 50 ms), but post_callback_renderer_accesses == 1 MUST fail!
        cand = {
            **_base_meta(),
            "benchmarks": {
                "B18": {
                    "budget_id": "B18",
                    "samples": [5.0, 5.1, 4.9, 5.0, 5.2],
                    "counts": {"post_callback_renderer_accesses": 1},
                }
            },
        }
        report = bc_cmp.compare_records(None, cand, resamples=10_000, seed=7)
        self.assertEqual(report["overall_verdict"], "fail")

    def test_12_b08_flags_individual_kernel_over_1_30(self) -> None:
        base = {
            **_base_meta(),
            "benchmarks": {
                "B08": {
                    "budget_id": "B08",
                    "kernels": {"fast_a": [10.0] * 5, "fast_b": [10.0] * 5, "slow_c": [10.0] * 5},
                }
            },
        }
        cand = {
            **_base_meta(),
            "benchmarks": {
                "B08": {
                    "budget_id": "B08",
                    "kernels": {"fast_a": [8.5] * 5, "fast_b": [8.5] * 5, "slow_c": [13.5] * 5},
                }
            },
        }
        report = bc_cmp.compare_records(base, cand, resamples=10_000, seed=7)
        r = report["results"][0]
        self.assertEqual(len(r["flagged_kernels"]), 1)
        self.assertEqual(r["flagged_kernels"][0]["kernel"], "slow_c")


if __name__ == "__main__":
    unittest.main()
