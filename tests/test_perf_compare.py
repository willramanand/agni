"""Unit & negative-control verification suite for I01 scripts/perf_compare."""

from __future__ import annotations

import json
import math
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

from perf_compare import SCHEMA_SAMPLE  # noqa: E402
from perf_compare.adapters import probe_all_adapters  # noqa: E402
from perf_compare.export import export_public_bundle, load_samples_ndjson, write_evidence_bundle  # noqa: E402
from perf_compare.fixtures import (  # noqa: E402
    flat_expected_token,
    flat_spec,
    generate_flat_agni,
    generate_flat_cpp,
    generate_flat_rust,
    runtime_dot_oracle,
)
from perf_compare.oracle import (  # noqa: E402
    audit_run_integrity,
    verify_classic_exit,
    verify_flat_output,
    verify_source_restored,
)
from perf_compare.stats import (  # noqa: E402
    geometric_mean,
    nearest_rank_percentile,
    speedup_ratio,
    summarize_samples,
    time_reduction_pct,
)


def _make_sample(**overrides: object) -> dict[str, object]:
    base: dict[str, object] = {
        "schema": SCHEMA_SAMPLE,
        "run": "r1",
        "session": "s1",
        "trial": 1,
        "pair": 1,
        "arm": "baseline",
        "order": "AB",
        "tool": "agni",
        "tool_revision": "agni 0.17.1@deadbeef",
        "case": "flat-25",
        "edit": "middle-constant",
        "source_before": "aaa",
        "source_after": "bbb",
        "profile": "dev",
        "cache": "warm-disk",
        "safety": "checked",
        "proof_mode": "not-applicable",
        "measurement": "edit-to-executable",
        "wall_ns": 100_000_000,
        "cpu_ns": 80_000_000,
        "peak_rss_bytes": 64_000_000,
        "compiler_exit": 0,
        "oracle": "pass",
        "status": "measured",
    }
    base.update(overrides)
    return base


class PerfCompareTests(unittest.TestCase):
    def test_01_math_and_m2_reference_identities(self) -> None:
        self.assertEqual(nearest_rank_percentile(range(1, 101), 0.95), 95.0)
        self.assertAlmostEqual(speedup_ratio(300.0, 150.0), 2.0)
        self.assertAlmostEqual(time_reduction_pct(300.0, 150.0), 50.0)
        self.assertAlmostEqual(geometric_mean([0.5, 2.0]), 1.0)
        # M2 overflow boundaries for 255*255 byte products in i32
        term = 255 * 255
        max_i32 = (1 << 31) - 1
        self.assertEqual(256 * term, 16_646_400)
        self.assertTrue(33_025 * term <= max_i32 < 33_026 * term)
        self.assertEqual(runtime_dot_oracle(0), 0)
        self.assertGreater(runtime_dot_oracle(256), 0)

    def test_02_negative_controls_detect_all_i01_faults(self) -> None:
        # 1. Stale output detection
        spec = flat_spec(5)
        tok_old = flat_expected_token(spec, 0)
        tok_new = flat_expected_token(spec, 42)
        self.assertNotEqual(tok_old, tok_new)
        self.assertFalse(verify_flat_output(tok_old, tok_new, 0).passed)
        self.assertTrue(verify_flat_output(tok_new + "\n", tok_new, 0).passed)
        self.assertTrue(verify_classic_exit(108, 108).passed)
        self.assertFalse(verify_classic_exit(0, 108).passed)

        # 2. Dropped samples
        s_base = _make_sample(pair=1, arm="baseline")
        s_cand = _make_sample(pair=1, arm="candidate")
        findings = audit_run_integrity([s_base, s_cand], expected_pairs=2)
        self.assertTrue(any("dropped samples" in f for f in findings), findings)

        # 3. Mismatched compiler revision
        findings_rev = audit_run_integrity(
            [s_base, _make_sample(pair=1, arm="candidate", tool_revision="agni 0.16.0@wrong")],
            expected_revisions={"baseline": "agni 0.17.1@deadbeef", "candidate": "agni 0.17.1@deadbeef"},
        )
        self.assertTrue(any("mismatched compiler revision" in f for f in findings_rev), findings_rev)

        # 4. Reused cold cache
        findings_cold = audit_run_integrity([_make_sample(cache="cold", reused_cache=True)])
        self.assertTrue(any("illegally reused cache" in f for f in findings_cold), findings_cold)

        # 5. Inverted timer
        findings_inv = audit_run_integrity([_make_sample(t_start_ns=500, t_end_ns=100)])
        self.assertTrue(any("inverted monotonic timer" in f for f in findings_inv), findings_inv)

        # 6. Unequal semantics mixed in same group
        findings_sem = audit_run_integrity(
            [
                _make_sample(pair=1, arm="baseline", safety="checked", proof_mode="proved"),
                _make_sample(pair=1, arm="candidate", safety="checked", proof_mode="unproved"),
            ]
        )
        self.assertTrue(any("unequal semantics" in f for f in findings_sem), findings_sem)

    def test_03_source_restoration_and_flat_generators(self) -> None:
        spec = flat_spec(5)
        with tempfile.TemporaryDirectory(prefix="i01_fix_") as td:
            root = Path(td)
            m_agni = generate_flat_agni(spec, root / "agni", salt=0)
            m_rust = generate_flat_rust(spec, root / "rust", salt=0)
            m_cpp = generate_flat_cpp(spec, root / "cpp", salt=0, checked=True)
            self.assertEqual(m_agni["expected_token"], m_rust["expected_token"])
            self.assertEqual(m_agni["expected_token"], m_cpp["expected_token"])
            # Mutate and verify broken restoration is caught
            tf = root / "agni" / m_agni["target_file"]
            tf.write_text(tf.read_text(encoding="utf-8") + "\n// dirty\n", encoding="utf-8")
            self.assertFalse(verify_source_restored(root / "agni", m_agni["tree_digest"]).passed)
            generate_flat_agni(spec, root / "agni", salt=0)
            self.assertTrue(verify_source_restored(root / "agni", m_agni["tree_digest"]).passed)

    def test_04_summary_regeneration_and_public_redaction_canary(self) -> None:
        samples = [
            _make_sample(pair=i, arm="baseline", wall_ns=100_000_000 + i * 1000)
            for i in range(1, 13)
        ] + [
            _make_sample(pair=i, arm="candidate", wall_ns=80_000_000 + i * 1000, trial=i + 12)
            for i in range(1, 13)
        ]
        manifest = {
            "schema": "agni-comparison-manifest/1",
            "run_id": "test-run",
            "created_utc": "2026-12-28T00:00:00+00:00",
            "repo_commit": "7b9fc354a8a8772af93741051c64d37553190829",
            "repo_dirty": False,
            "host": {"os": "win32", "machine": "AMD64", "logical_cpus": 16, "memory_bytes": 1024, "wsl": False},
            "tools": {"agni": {"tool": "agni", "status": "available", "reason": "ok", "revision": "0.17.1", "binary": "C:\\Users\\secretuser\\agni.exe"}},
            "settings": {"pairs": 12},
        }
        with tempfile.TemporaryDirectory(prefix="i01_exp_") as td:
            src = Path(td) / "raw"
            pub = Path(td) / "public"
            s1 = write_evidence_bundle(src, manifest=manifest, samples=samples, reproduce_cmd="echo ok", bootstrap_resamples=1000)
            reloaded = load_samples_ndjson(src / "samples.ndjson")
            s2 = summarize_samples(reloaded, bootstrap_resamples=1000)
            self.assertEqual(s1, s2)
            self.assertAlmostEqual(s2["groups"][0]["paired"]["wall_speedup"], 1.25, places=3)

            # Public export strips private binary path and passes redaction check.
            pub_sum = export_public_bundle(src, pub, extra_canaries=("SECRET_CANARY_XYZ",), bootstrap_resamples=1000)
            self.assertEqual(pub_sum["total_samples"], 24)
            self.assertNotIn("secretuser", (pub / "manifest.json").read_text(encoding="utf-8"))

            # Inject a private path canary into an allowlisted field and verify export blocks it!
            poisoned_samples = list(samples)
            poisoned_samples[0] = _make_sample(pair=1, arm="baseline", run="C:\\Users\\alice\\private")
            src_bad = Path(td) / "raw_bad"
            write_evidence_bundle(src_bad, manifest=manifest, samples=poisoned_samples, reproduce_cmd="echo ok", bootstrap_resamples=100)
            with self.assertRaises(ValueError):
                export_public_bundle(src_bad, Path(td) / "pub_bad", bootstrap_resamples=100)

    def test_05_five_adapters_report_honest_capabilities(self) -> None:
        rep = probe_all_adapters(agni_bin=ROOT / "nonexistent-agni")
        self.assertEqual(set(rep.keys()), {"agni", "blood", "rattle", "rust", "cpp"})
        self.assertEqual(rep["agni"].status, "unavailable")
        for tool_name, item in rep.items():
            self.assertIn(item.status, ("available", "unavailable"), tool_name)
            self.assertTrue(item.reason, tool_name)


if __name__ == "__main__":
    unittest.main()
