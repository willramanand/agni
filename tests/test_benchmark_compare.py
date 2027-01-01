#!/usr/bin/env python3
"""XC-057 verification suite for scripts/benchmark_compare.py (§13.3.6 boundaries)."""

from __future__ import annotations

import csv
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))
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

    def test_13_hand_computed_positive_ratio_control(self) -> None:
        base = _record(benchmarks={"B01": {"samples": [50.0, 50.0, 50.0, 50.0, 50.0], "unit": "ms", "budget_id": "B01"}})
        cand = _record(benchmarks={"B01": {"samples": [100.0, 100.0, 100.0, 100.0, 100.0], "unit": "ms", "budget_id": "B01"}})
        report = bc.compare_records(base, cand, resamples=1000, seed=42)
        row = report["results"][0]
        self.assertEqual(report["overall_verdict"], "fail")
        self.assertAlmostEqual(row["paired_slowdown_median"], 2.0, places=9)
        self.assertAlmostEqual(row["ci95_low"], 2.0, places=9)
        self.assertAlmostEqual(row["ci95_high"], 2.0, places=9)
        self.assertAlmostEqual(row["median_delta"], 50.0, places=9)


class BenchRunnerAbRegressionTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-w1-d2-bench-"))
        self.exe_suffix = ".exe" if sys.platform == "win32" else ""
        self.proj = self.tmp / "bench_proj"
        (self.proj / "src").mkdir(parents=True, exist_ok=True)
        (self.proj / "agni.toml").write_text('[package]\nname = "bench_proj"\nversion = "0.1.0"\n', encoding="utf-8")
        (self.proj / "src" / "main.agni").write_text(
            "module main;\n"
            "import std::hint;\n"
            "import std::test;\n"
            "fn main(): i32 { return 0; }\n"
            'bench "work" (b: &mut test::Bencher) {\n'
            "    var acc: u64 = 1;\n"
            "    while (b.next()) {\n"
            "        for (i in 0..16) {\n"
            "            acc = acc +% hint::black_box((i as u64) + 3);\n"
            "        }\n"
            "        acc = hint::black_box(acc);\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run_agni(self, args: list[str]) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        return subprocess.run([str(CAND_AGNI), *args], capture_output=True, text=True, env=env, timeout=180)

    def _build_ab_helper(self, name: str, entries: list[tuple[str, str, str]]) -> Path:
        """Build a tiny real Agni executable implementing --agni-bench-list / --agni-bench-run."""
        src = self.tmp / f"{name}.agni"
        out = self.tmp / f"{name}{self.exe_suffix}"
        list_lines = "\n".join(f'        discard io::println("{mod}\\t{bname}");' for mod, bname, _ in entries)
        run_branches = []
        for idx, (_, _, body) in enumerate(entries):
            prefix = "if" if idx == 0 else "else if"
            run_branches.append(
                f'        {prefix} (args[2].as_bytes().eq("{idx}".bytes())) {{\n{body}\n        }}'
            )
        src.write_text(
            "module main;\n"
            "import std::env;\n"
            "import std::fs;\n"
            "import std::fs::File;\n"
            "import std::io::stdio as io;\n"
            "fn emit_samples(idx: i32, wall: i32) {\n"
            '    discard io::println($"agni-bench-sample {idx} 100 {wall}");\n'
            '    discard io::println($"agni-bench-end {idx} {wall} 0");\n'
            "}\n"
            "fn main(): i32 {\n"
            "    let args = env::args();\n"
            '    if (args.len() >= 2 && args[1].as_bytes().eq("--agni-bench-list".bytes())) {\n'
            f"{list_lines}\n"
            "        return 0;\n"
            "    }\n"
            '    if (args.len() >= 3 && args[1].as_bytes().eq("--agni-bench-run".bytes())) {\n'
            + "\n".join(run_branches)
            + "\n        return 0;\n"
            "    }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        res = self._run_agni(["build", str(src), "-o", str(out), "--cache-root", str(self.tmp / f"cache_{name}")])
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        return out

    def _run_bench_json(self, *extra: str) -> tuple[int, dict]:
        res = self._run_agni(["bench", "--manifest-path", str(self.proj / "agni.toml"), "--offline", "--json", *extra])
        payload = json.loads(res.stdout) if res.stdout.strip() else {}
        return res.returncode, payload

    def test_cr052_ab_all_zero_medians_returns_error(self) -> None:
        ab_zero = self._build_ab_helper("ab_zero", [("main", "work", "            emit_samples(0, 0);")])
        rc, payload = self._run_bench_json("--ab", str(ab_zero))
        self.assertNotEqual(rc, 0, payload)
        self.assertEqual(payload.get("status"), "error", payload)
        row = payload["bench_cases"][0]
        self.assertIsNone(row["ratio_median"], row)
        self.assertIsNone(row["ratio_min"], row)
        self.assertIsNone(row["ratio_max"], row)
        err_msg = json.dumps(payload).lower()
        self.assertIn("unavailable", err_msg)

    def test_cr052_ab_mixed_valid_rounds_computes_ratio(self) -> None:
        state_file = (self.tmp / "round_toggle.txt").as_posix()
        body = (
            f'            let state_path = "{state_file}";\n'
            "            var wall: i32 = 0;\n"
            "            match fs::read_to_string(state_path) {\n"
            "                ok(txt) => {\n"
            '                    if (txt.as_bytes().eq("1".bytes())) {\n'
            "                        wall = 1000;\n"
            "                    }\n"
            "                },\n"
            "                err(_) => {},\n"
            "            }\n"
            '            var next_state = "1";\n'
            "            if (wall != 0) {\n"
            '                next_state = "0";\n'
            "            }\n"
            "            match File::create(state_path) {\n"
            "                ok(f) => {\n"
            "                    var handle = move f;\n"
            "                    discard handle.write(next_state.bytes());\n"
            "                },\n"
            "                err(_) => {},\n"
            "            }\n"
            "            emit_samples(0, wall);"
        )
        ab_mixed = self._build_ab_helper("ab_mixed", [("main", "work", body)])
        rc, payload = self._run_bench_json("--ab", str(ab_mixed))
        self.assertEqual(rc, 0, payload)
        self.assertEqual(payload.get("status"), "success", payload)
        row = payload["bench_cases"][0]
        self.assertIsNotNone(row["ratio_median"], row)
        self.assertGreater(row["ratio_median"], 0.0, row)
        self.assertLessEqual(row["ratio_min"], row["ratio_median"], row)
        self.assertGreaterEqual(row["ratio_max"], row["ratio_median"], row)

    def test_cr052_ab_disjoint_and_empty_matched_sets_fail_listing_unmatched(self) -> None:
        ab_disjoint = self._build_ab_helper("ab_disjoint", [("other_mod", "only_right", "            emit_samples(0, 1000);")])
        rc, payload = self._run_bench_json("--ab", str(ab_disjoint))
        self.assertNotEqual(rc, 0, payload)
        err_text = json.dumps(payload)
        self.assertIn("main::work", err_text)
        self.assertIn("other_mod::only_right", err_text)

        rc_empty, payload_empty = self._run_bench_json("nonexistent_filter", "--ab", str(ab_disjoint))
        self.assertNotEqual(rc_empty, 0, payload_empty)
        empty_text = json.dumps(payload_empty)
        self.assertIn("main::work", empty_text)
        self.assertIn("other_mod::only_right", empty_text)

    def test_cr053_ab_ambiguous_short_name_fails_in_both_orders(self) -> None:
        ab_fwd = self._build_ab_helper(
            "ab_ambig_fwd",
            [
                ("mod_a", "work", "            emit_samples(0, 1000);"),
                ("mod_b", "work", "            emit_samples(1, 5000);"),
            ],
        )
        ab_rev = self._build_ab_helper(
            "ab_ambig_rev",
            [
                ("mod_b", "work", "            emit_samples(0, 5000);"),
                ("mod_a", "work", "            emit_samples(1, 1000);"),
            ],
        )
        for label, binary in (("forward", ab_fwd), ("reversed", ab_rev)):
            with self.subTest(order=label):
                rc, payload = self._run_bench_json("--ab", str(binary))
                self.assertNotEqual(rc, 0, payload)
                err_text = json.dumps(payload).lower()
                self.assertIn("ambiguous", err_text)
                self.assertIn("mod_a::work", err_text)
                self.assertIn("mod_b::work", err_text)

    def test_cr053_ab_exact_qualification_wins_over_colliding_short_names(self) -> None:
        # Place huge decoy first (10_000_000 ns/iter) and exact match second (10 ns/iter).
        ab_exact = self._build_ab_helper(
            "ab_exact",
            [
                ("aaa", "work", "            emit_samples(0, 1000000000);"),
                ("main", "work", "            emit_samples(1, 1000);"),
            ],
        )
        rc, payload = self._run_bench_json("--ab", str(ab_exact))
        self.assertEqual(rc, 0, payload)
        row = payload["bench_cases"][0]
        # Against decoy (1e7 ns/iter), ratio would be ~1e-6; exact match (10 ns/iter) gives >> 1e-3.
        self.assertGreater(row["ratio_median"], 0.001, row)


if __name__ == "__main__":
    unittest.main()
