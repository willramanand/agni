"""Test-Perf P07 verification: content-addressed verdict cache keys, allowlist, audit, eviction."""

from __future__ import annotations

from dataclasses import replace
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.verdict_cache import (
    LocalVerdictCache,
    VerdictKeyInputs,
    is_eligible,
    should_audit_hit,
)


def _sample_inputs(**overrides) -> VerdictKeyInputs:
    base = VerdictKeyInputs(
        case_id="fmt-lexer::corpus::examples/hello.agni",
        family="fmt-lexer-case",
        variant="default",
        test_impl_digest="impl-1",
        oracle_digest="oracle-1",
        options={"mode": "lexer"},
        toolchain_digest="tc-1",
        stdlib_digest="std-1",
        target="windows-x64",
        profile="release",
        sanitizer="none",
        source_closure_digests={"examples/hello.agni": "sha-a"},
        fixture_digest="fix-1",
        absent_paths=("local.toml",),
        relevant_env={"LC_ALL": "C"},
        execution_mode="batch",
        isolation_mode="worker-reset",
    )
    return replace(base, **overrides)


class TestTP07VerdictCache(unittest.TestCase):
    def test_01_every_key_group_mutation_invalidates_digest_v18(self):
        base = _sample_inputs()
        base_key = base.compute_key()
        mutations = [
            _sample_inputs(case_id="other-case"),
            _sample_inputs(oracle_digest="oracle-2"),
            _sample_inputs(options={"mode": "layout"}),
            _sample_inputs(toolchain_digest="tc-2"),
            _sample_inputs(target="linux-x64"),
            _sample_inputs(sanitizer="asan"),
            _sample_inputs(source_closure_digests={"examples/hello.agni": "sha-b"}),
            _sample_inputs(absent_paths=("local.toml", "extra.agni")),
            _sample_inputs(relevant_env={"LC_ALL": "en_US.UTF-8"}),
            _sample_inputs(execution_mode="legacy"),
            _sample_inputs(namespace="v2"),
        ]
        for mutated in mutations:
            self.assertNotEqual(mutated.compute_key(), base_key)

    def test_02_eligibility_and_never_cache_failures_or_ineligible_v19(self):
        self.assertTrue(is_eligible("fmt-lexer-case"))
        self.assertFalse(is_eligible("fmt-lexer-case", classification="fuzz"))
        self.assertFalse(is_eligible("user-app-unit"))
        self.assertFalse(is_eligible("native-test", classification="native-runtime"))

        with tempfile.TemporaryDirectory(prefix="tp07-cache-") as td:
            cache = LocalVerdictCache(Path(td), mode="use", audit_rate=0.0)
            inp = _sample_inputs()
            # Failed/skipped outcomes must never publish.
            for bad_outcome in ("fresh_fail", "skipped", "cancelled", "infra_error"):
                self.assertFalse(cache.publish(inp, outcome=bad_outcome, elapsed_ms=10.0, output_digest="d1"))
            self.assertEqual(cache.lookup(inp).status, "miss")

            # Ineligible family must never publish or hit.
            inelig = _sample_inputs(family="user-app-unit")
            self.assertFalse(cache.publish(inelig, outcome="fresh_pass", elapsed_ms=10.0, output_digest="d1"))
            self.assertEqual(cache.lookup(inelig).status, "ineligible")

            # Eligible fresh_pass publishes atomically and hits cleanly.
            self.assertTrue(cache.publish(inp, outcome="fresh_pass", elapsed_ms=12.5, output_digest="d1", now=1000.0))
            hit = cache.lookup(inp, now=1005.0)
            self.assertEqual(hit.status, "hit")
            self.assertEqual(hit.verdict["output_digest"], "d1")

            # Corrupt record on disk must fail closed (never stale pass).
            entry_path = cache._entry_path(inp.compute_key())
            entry_path.write_text("{corrupt json", encoding="utf-8")
            self.assertEqual(cache.lookup(inp, now=1006.0).status, "corrupt")

    def test_03_modes_rotating_audit_and_eviction(self):
        # Rotating epoch audits different cases across epochs.
        audited_e1 = {i for i in range(400) if should_audit_hit(f"case-{i}", epoch=1, rate=0.05)}
        audited_e2 = {i for i in range(400) if should_audit_hit(f"case-{i}", epoch=2, rate=0.05)}
        self.assertTrue(5 <= len(audited_e1) <= 45)
        self.assertNotEqual(audited_e1, audited_e2)

        with tempfile.TemporaryDirectory(prefix="tp07-evict-") as td:
            root = Path(td)
            verify_cache = LocalVerdictCache(root, mode="verify", audit_rate=0.0)
            inp = _sample_inputs()
            self.assertTrue(verify_cache.publish(inp, outcome="fresh_pass", elapsed_ms=5.0, output_digest="x", now=100.0))
            # Verify mode forces re-execution of every would-be hit.
            self.assertEqual(verify_cache.lookup(inp, now=105.0).status, "audit_reexec")

            # Age + size eviction.
            small_cache = LocalVerdictCache(root, mode="use", max_bytes=350, max_age_seconds=50.0, audit_rate=0.0)
            for i in range(4):
                ci = _sample_inputs(case_id=f"c-{i}")
                small_cache.publish(ci, outcome="fresh_pass", elapsed_ms=1.0, output_digest="ok", now=100.0 + i)
            evicted = small_cache.evict(now=120.0)
            self.assertGreaterEqual(evicted, 2)
            # Expired entries evicted when clock advances past max_age_seconds.
            evicted_age = small_cache.evict(now=500.0)
            self.assertGreaterEqual(evicted_age, 1)


if __name__ == "__main__":
    unittest.main()
