"""Test-Perf P00: Evidence schema (`agni-test-evidence/1`) and paired bootstrap statistics."""

from __future__ import annotations

import math
import random
import statistics
from typing import Any

from test_perf import SCHEMA_EVIDENCE

REQUIRED_TOP_LEVEL = (
    "schema",
    "phase",
    "experiment",
    "status",
    "reference",
    "candidate",
    "host",
    "workload",
    "policy",
    "schedule",
    "accounting",
    "paired_samples",
    "excluded_pairs",
    "summary",
    "comparison",
    "artifacts",
    "decision",
)

REQUIRED_ACCOUNTING = (
    "selected",
    "fresh_pass",
    "fresh_fail",
    "skipped",
    "reused",
    "infra_error",
    "cancelled",
    "unstarted",
)


def empty_evidence(phase: str, experiment: str, workload_id: str) -> dict[str, Any]:
    return {
        "schema": SCHEMA_EVIDENCE,
        "phase": phase,
        "experiment": experiment,
        "status": "unrun",
        "reference": {"commit": None, "tool_digest": None, "harness_digest": None},
        "candidate": {"commit": None, "tool_digest": None, "harness_digest": None},
        "host": {"os": None, "cpu": None, "memory_bytes": None, "toolchain": None},
        "workload": {"id": workload_id, "inventory_digest": None, "fixture_digest": None},
        "policy": {"scope": "full", "result_reuse": False, "worker_mode": "fresh"},
        "schedule": {"plan_digest": None, "outer_jobs": None, "inner_jobs": None},
        "accounting": {k: None for k in REQUIRED_ACCOUNTING},
        "paired_samples": [],
        "excluded_pairs": [],
        "summary": {"median_ratio": None, "interval95": None, "p95_ms": None},
        "comparison": {"missing": None, "unexpected": None, "mismatches": None},
        "artifacts": [],
        "decision": None,
    }


def _percentile(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        raise ValueError("empty sample list")
    k = (len(sorted_vals) - 1) * p
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (k - lo)


def summarize_paired_samples(
    paired_samples: list[dict[str, Any]],
    *,
    resamples: int = 10_000,
    seed: int = 20261226,
) -> dict[str, Any]:
    """Recompute paired summary from raw observations. Rejects failed samples."""
    if not paired_samples:
        return {
            "count": 0,
            "base_median_ms": None,
            "cand_median_ms": None,
            "median_diff_ms": None,
            "median_ratio": None,
            "speedup": None,
            "base_iqr_ms": None,
            "cand_iqr_ms": None,
            "interval95": None,
            "p95_ms": None,
        }
    base_ms: list[float] = []
    cand_ms: list[float] = []
    ratios: list[float] = []
    diffs: list[float] = []
    for pair in paired_samples:
        if pair.get("base_rc", 0) != 0 or pair.get("cand_rc", 0) != 0:
            raise ValueError(
                f"Cannot aggregate failed pair {pair.get('pair_id')}: "
                f"base_rc={pair.get('base_rc')} cand_rc={pair.get('cand_rc')}"
            )
        b = float(pair["base_ms"])
        c = float(pair["cand_ms"])
        if b <= 0.0 or c <= 0.0:
            raise ValueError(f"Non-positive elapsed time in pair {pair.get('pair_id')}: {b}, {c}")
        base_ms.append(b)
        cand_ms.append(c)
        ratios.append(c / b)
        diffs.append(c - b)

    b_sorted = sorted(base_ms)
    c_sorted = sorted(cand_ms)
    med_b = statistics.median(b_sorted)
    med_c = statistics.median(c_sorted)
    med_ratio = statistics.median(ratios)
    med_diff = statistics.median(diffs)
    rng = random.Random(seed)
    n = len(ratios)
    boot: list[float] = []
    for _ in range(resamples):
        draw = [ratios[rng.randrange(n)] for _ in range(n)]
        boot.append(statistics.median(draw))
    boot.sort()
    ci_lo = _percentile(boot, 0.025)
    ci_hi = _percentile(boot, 0.975)
    return {
        "count": n,
        "base_median_ms": round(med_b, 3),
        "cand_median_ms": round(med_c, 3),
        "median_diff_ms": round(med_diff, 3),
        "median_ratio": round(med_ratio, 4),
        "speedup": round(1.0 / med_ratio, 4) if med_ratio > 0 else None,
        "base_iqr_ms": round(_percentile(b_sorted, 0.75) - _percentile(b_sorted, 0.25), 3),
        "cand_iqr_ms": round(_percentile(c_sorted, 0.75) - _percentile(c_sorted, 0.25), 3),
        "interval95": [round(ci_lo, 4), round(ci_hi, 4)],
        "p95_ms": round(_percentile(c_sorted, 0.95), 3) if n >= 60 else None,
    }


def validate_evidence(record: dict[str, Any], *, require_adopted: bool = False) -> list[str]:
    """Validate an `agni-test-evidence/1` record and cross-check its accounting and summary."""
    errors: list[str] = []
    if record.get("schema") != SCHEMA_EVIDENCE:
        errors.append(f"unexpected schema: {record.get('schema')!r}")
    for key in REQUIRED_TOP_LEVEL:
        if key not in record:
            errors.append(f"missing required field: {key}")
    acc = record.get("accounting") or {}
    for key in REQUIRED_ACCOUNTING:
        if key not in acc:
            errors.append(f"missing accounting field: {key}")
    if require_adopted:
        if record.get("status") == "unrun":
            errors.append("adopted record cannot have status='unrun'")
        if any(acc.get(k) is None for k in REQUIRED_ACCOUNTING):
            errors.append("adopted record has null accounting fields")
        if record.get("decision") not in ("adopt", "retain-opt-in", "reject", "blocked"):
            errors.append(f"invalid decision: {record.get('decision')!r}")
        comp = record.get("comparison") or {}
        if comp.get("missing") not in (0, None) or comp.get("mismatches") not in (0, None):
            if record.get("decision") == "adopt":
                errors.append(f"cannot adopt with comparison mismatches: {comp}")
    samples = record.get("paired_samples") or []
    if samples:
        try:
            recomputed = summarize_paired_samples(samples, resamples=1000)
            declared_ratio = (record.get("summary") or {}).get("median_ratio")
            if declared_ratio is not None and abs(declared_ratio - recomputed["median_ratio"]) > 1e-3:
                errors.append(
                    f"summary median_ratio {declared_ratio} != recomputed {recomputed['median_ratio']}"
                )
        except ValueError as exc:
            errors.append(str(exc))
    return errors
