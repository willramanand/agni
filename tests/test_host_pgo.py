"""Tests for scripts/train_host_pgo.py and scripts/profile_compiler.py."""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import profile_compiler as pc  # noqa: E402
import train_host_pgo as pgo  # noqa: E402


_SAMPLE_PROFDATA_SHOW = """\
Instrumentation level: IR
Total functions: 42
Maximum function count: 120000
Maximum internal block count: 85000
Total number of blocks: 310
Total count: 450000
Top 20 functions with the largest internal block counts:
  Lexer::NextToken, max count = 85000
  Interner::Intern, max count = 64000
  TypeIdentity::Encode, max count = 41000
"""


class TrainHostPgoTests(unittest.TestCase):
    def test_exact_frozen_mix_weights(self) -> None:
        for total in (20, 40, 100):
            counts = pgo.allocate_mix(total)
            self.assertEqual(sum(counts.values()), total)
            self.assertEqual(counts["checks"] * 100, total * 25)
            self.assertEqual(counts["builds"] * 100, total * 25)
            self.assertEqual(counts["incremental_edits"] * 100, total * 20)
            self.assertEqual(counts["generic_async_mixed"] * 100, total * 15)
            self.assertEqual(counts["invalid"] * 100, total * 10)
            self.assertEqual(counts["interactive_daemon"] * 100, total * 5)

    def test_allocate_mix_rejects_invalid_totals(self) -> None:
        for bad in (0, -20, 1, 10, 25):
            with self.assertRaises(ValueError):
                pgo.allocate_mix(bad)

    def test_dry_run_cli(self) -> None:
        proc = subprocess.run(
            [sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"), "--dry-run", "--total-invocations", "40"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        plan = json.loads(proc.stdout)
        self.assertEqual(plan["total_invocations"], 40)
        self.assertEqual(
            plan["counts"],
            {
                "checks": 10,
                "builds": 10,
                "incremental_edits": 8,
                "generic_async_mixed": 6,
                "invalid": 4,
                "interactive_daemon": 2,
            },
        )
        self.assertEqual(len(plan["invocations"]), 40)
        self.assertEqual(len(plan["training_corpus_digest"]), 64)
        # Determinism check
        proc2 = subprocess.run(
            [sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"), "--dry-run", "--total-invocations", "40"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc2.returncode, 0)
        self.assertEqual(json.loads(proc2.stdout)["training_corpus_digest"], plan["training_corpus_digest"])

    def test_parse_profdata_show(self) -> None:
        summary = pgo.parse_profdata_show(_SAMPLE_PROFDATA_SHOW)
        self.assertEqual(summary["instrumentation_level"], "IR")
        self.assertEqual(summary["total_functions"], 42)
        self.assertEqual(summary["max_function_count"], 120000)
        self.assertEqual(summary["max_internal_block_count"], 85000)
        self.assertEqual(summary["total_blocks"], 310)
        self.assertEqual(summary["total_count"], 450000)
        self.assertEqual(len(summary["top_functions"]), 3)
        self.assertEqual(summary["top_functions"][0], {"name": "Lexer::NextToken", "max_count": 85000})

    def _make_valid_bundle(self, tmp: Path) -> tuple[Path, Path]:
        prof = tmp / pgo.PROFILE_FILENAME
        prof.write_bytes(pgo.INDEXED_PROFDATA_MAGIC + b"\x01\x02\x03\x04" * 32)
        cov = pgo.parse_profdata_show(_SAMPLE_PROFDATA_SHOW)
        prov_data = pgo.build_provenance(
            source_commit="abc123def4567890abc123def4567890abc123de",
            clang_version="23.1.1",
            clang_version_full="clang version 23.1.1",
            llvm_profdata_version="23.1.1",
            llvm_profdata_version_full="LLVM version 23.1.1",
            cmake_options={"AGNI_HOST_PGO_MODE": "GENERATE", "AGNI_HOST_LTO": "OFF"},
            training_corpus_digest="0" * 64,
            invocation_mix={"total": 20, "counts": pgo.allocate_mix(20), "executed": pgo.allocate_mix(20)},
            raw_profile_count=4,
            raw_profile_bytes=2048,
            profile_path=prof,
            coverage_summary=cov,
        )
        prov = tmp / pgo.PROVENANCE_FILENAME
        prov.write_text(json.dumps(prov_data, indent=2), encoding="utf-8")
        return prov, prof

    def test_provenance_validation_cases(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            prov, prof = self._make_valid_bundle(tmp)

            # Valid
            ok, errs = pgo.validate_provenance(
                prov,
                prof,
                expected_commit="abc123def4567890abc123def4567890abc123de",
                expected_clang="23.1.1",
            )
            self.assertTrue(ok, errs)
            self.assertEqual(errs, [])

            # CLI --validate valid
            proc = subprocess.run(
                [
                    sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"),
                    "--validate",
                    "--provenance", str(prov),
                    "--profile", str(prof),
                    "--expected-commit", "abc123def4567890abc123def4567890abc123de",
                    "--expected-clang", "23.1.1",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertTrue(json.loads(proc.stdout)["valid"])

            # Missing provenance
            ok, errs = pgo.validate_provenance(tmp / "nope.json", prof)
            self.assertFalse(ok)
            self.assertTrue(any("missing provenance" in e for e in errs))

            # Missing profile
            ok, errs = pgo.validate_provenance(prov, tmp / "nope.profdata")
            self.assertFalse(ok)
            self.assertTrue(any("missing profile" in e for e in errs))

            # Empty profile
            empty = tmp / "empty.profdata"
            empty.write_bytes(b"")
            ok, errs = pgo.validate_provenance(prov, empty)
            self.assertFalse(ok)
            self.assertTrue(any("empty profile" in e for e in errs))

            # Stale clang version
            ok, errs = pgo.validate_provenance(prov, prof, expected_clang="22.1.0")
            self.assertFalse(ok)
            self.assertTrue(any("stale clang_version" in e for e in errs))

            # Stale commit
            ok, errs = pgo.validate_provenance(prov, prof, expected_commit="deadbeef" * 5)
            self.assertFalse(ok)
            self.assertTrue(any("stale source_commit" in e for e in errs))

            # Truncated profile
            trunc = tmp / "trunc.profdata"
            trunc.write_bytes(prof.read_bytes()[:-16])
            ok, errs = pgo.validate_provenance(prov, trunc)
            self.assertFalse(ok)
            self.assertTrue(any("size mismatch" in e for e in errs))

            # Corrupted digest (same length, flipped byte)
            bad_bytes = bytearray(prof.read_bytes())
            bad_bytes[-1] ^= 0xFF
            corrupt = tmp / "corrupt.profdata"
            corrupt.write_bytes(bytes(bad_bytes))
            ok, errs = pgo.validate_provenance(prov, corrupt)
            self.assertFalse(ok)
            self.assertTrue(any("digest mismatch" in e for e in errs))

            # Bad magic header even when provenance matches size + digest
            bad_magic = tmp / "badmagic.profdata"
            bad_magic.write_bytes(b"NOTAPROF" + b"\x00" * 32)
            bm_prov_data = json.loads(prov.read_text(encoding="utf-8"))
            bm_prov_data["profile"]["size_bytes"] = bad_magic.stat().st_size
            bm_prov_data["profile"]["sha256"] = pgo.sha256_file(bad_magic)
            bm_prov = tmp / "bm.json"
            bm_prov.write_text(json.dumps(bm_prov_data), encoding="utf-8")
            ok, errs = pgo.validate_provenance(bm_prov, bad_magic)
            self.assertFalse(ok)
            self.assertTrue(any("magic header" in e for e in errs))

            # Bad schema
            bad_schema = tmp / "badschema.json"
            bs_data = json.loads(prov.read_text(encoding="utf-8"))
            bs_data["schema"] = "wrong/99"
            bad_schema.write_text(json.dumps(bs_data), encoding="utf-8")
            ok, errs = pgo.validate_provenance(bad_schema, prof)
            self.assertFalse(ok)
            self.assertTrue(any("schema" in e for e in errs))

            # Zero raw_profile_count
            zero_raw = tmp / "zeroraw.json"
            zr_data = json.loads(prov.read_text(encoding="utf-8"))
            zr_data["raw_profile_count"] = 0
            zero_raw.write_text(json.dumps(zr_data), encoding="utf-8")
            ok, errs = pgo.validate_provenance(zero_raw, prof)
            self.assertFalse(ok)
            self.assertTrue(any("raw_profile_count" in e for e in errs))


class ProfileCompilerTests(unittest.TestCase):
    def _write_sample_pair(self, tmp: Path, stem: str, *, with_detail: bool, scale: float) -> Path:
        base_path = tmp / f"{stem}.json"
        base = {
            "schema_version": "0.2",
            "cache_hit": False,
            "llvm_loaded": True,
            "milliseconds": {
                "parse": 10.0 * scale,
                "sema": 40.0 * scale,
                "sema.borrow": 15.0 * scale,
                "codegen": 50.0 * scale,
            },
            "nested_stages": ["sema.borrow"],
            "total_ms": 110.0 * scale,
            "untimed_ms": 10.0 * scale,
            "counters": {"modules_checked": 20},
            "memory": {"peak_rss_bytes": 1024, "working_set_bytes": 512},
        }
        base_path.write_text(json.dumps(base), encoding="utf-8")
        if with_detail:
            detail_path = Path(str(base_path) + ".detail.json")
            detail = {
                "schema_version": "0.2-detail",
                "cache_hit": False,
                "llvm_loaded": True,
                "total_ms": 110.0 * scale,
                "untimed_ms": 10.0 * scale,
                "top_level_stages_ms": {
                    "parse": 10.0 * scale,
                    "sema": 40.0 * scale,
                    "codegen": 50.0 * scale,
                },
                "nested_stages_ms": {"sema.borrow": 15.0 * scale},
                "exclusive_stages_ms": {
                    "parse": 10.0 * scale,
                    "sema": 25.0 * scale,
                    "codegen": 50.0 * scale,
                },
                "attempted_stages_ms": {"sema": 5.0 * scale},
                "adopted_stages_ms": {"parse": 10.0 * scale, "sema": 35.0 * scale, "codegen": 50.0 * scale},
                "critical_path_stages": [
                    {"stage": "codegen", "ms": 50.0 * scale, "exclusive_ms": 50.0 * scale},
                    {"stage": "sema", "ms": 40.0 * scale, "exclusive_ms": 25.0 * scale},
                    {"stage": "parse", "ms": 10.0 * scale, "exclusive_ms": 10.0 * scale},
                ],
                "retry_count": 1,
                "retries": {"summary_stale": 1},
                "reason_histograms": {},
                "memory": {"peak_rss_bytes": 2048, "working_set_bytes": 1024},
            }
            detail_path.write_text(json.dumps(detail), encoding="utf-8")
        return base_path

    def test_parse_and_aggregate_with_detail_and_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            p1 = self._write_sample_pair(tmp, "s1", with_detail=True, scale=1.0)
            p2 = self._write_sample_pair(tmp, "s2", with_detail=True, scale=3.0)
            s1 = pc.parse_timings_pair(p1)
            s2 = pc.parse_timings_pair(p2)
            self.assertTrue(s1["detail_available"])
            self.assertEqual(s1["peak_rss_bytes"], 2048)

            agg = pc.aggregate_samples([s1, s2])
            self.assertEqual(agg["sample_count"], 2)
            self.assertTrue(agg["detail_available"])
            self.assertEqual(agg["total_ms"]["median_ms"], 220.0)
            self.assertEqual(agg["retry_count_total"], 2)
            self.assertEqual([r["stage"] for r in agg["critical_path_stages"]], ["codegen", "sema", "parse"])
            self.assertAlmostEqual(agg["critical_path_stages"][1]["exclusive_median_ms"], 50.0)
            self.assertAlmostEqual(agg["critical_path_stages"][0]["share_of_total_pct"], 45.45, places=2)
            self.assertEqual(agg["nested_stages"][0]["stage"], "sema.borrow")

            # Fallback without 0.2-detail
            pf = self._write_sample_pair(tmp, "sf", with_detail=False, scale=1.0)
            sf = pc.parse_timings_pair(pf)
            self.assertFalse(sf["detail_available"])
            self.assertEqual(sf["exclusive_stages_ms"]["sema"], 25.0)
            self.assertEqual([c["stage"] for c in sf["critical_path_stages"]], ["codegen", "sema", "parse"])

            ranked = pc.rank_hotspots(
                [
                    {"workload": "classic-10k-build", "summary": agg},
                    {"workload": "classic-10k-check", "summary": pc.aggregate_samples([sf])},
                ]
            )
            self.assertEqual([r["stage"] for r in ranked], ["codegen", "sema", "parse"])
            self.assertEqual([r["rank"] for r in ranked], [1, 2, 3])
            self.assertEqual(ranked[0]["total_median_ms"], 150.0)

            report = {
                "schema": pc.PROFILE_SCHEMA,
                "created_at_utc": "2026-12-26T20:00:00+00:00",
                "binary": "agni.exe",
                "binary_version": "agni 0.12.1",
                "workloads": [
                    {"workload": "classic-10k-build", "summary": agg},
                    {"workload": "classic-10k-check", "summary": pc.aggregate_samples([sf])},
                ],
                "ranked_hotspots": ranked,
            }
            md = pc.render_markdown(report)
            self.assertIn("# Agni Stock Compiler Profile", md)
            self.assertIn("| 1 | `codegen` | 150.000 |", md)
            self.assertIn("no (0.2 fallback)", md)


if __name__ == "__main__":
    unittest.main()
