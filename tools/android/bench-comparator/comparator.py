"""Core statistical engine, JSON/CSV ingestion, and B01-B22 decision logic."""

from __future__ import annotations

from collections import defaultdict
import csv
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import random
from typing import Any, Callable

from . import DEFAULT_RESAMPLES, DEFAULT_SEED, SCHEMA_FORMAT, SCHEMA_VERSION
from .budgets import BUDGETS, BudgetSpec, CountConstraint, ThresholdConstraint, get_budget


class ValidationError(ValueError):
    """Typed comparator rejection error carrying a stable reason code."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


def normalize_arch(raw: Any) -> str:
    if not isinstance(raw, str) or not raw.strip():
        raise ValidationError("malformed_input", f"missing or invalid architecture: {raw!r}")
    low = raw.strip().lower()
    mapping = {
        "x86_64": "x86_64",
        "amd64": "x86_64",
        "x64": "x86_64",
        "aarch64": "aarch64",
        "arm64": "aarch64",
        "arm64-v8a": "aarch64",
    }
    return mapping.get(low, low)


def normalize_cpu_family(raw: Any) -> str:
    if not isinstance(raw, str) or not raw.strip():
        raise ValidationError("malformed_input", f"missing or invalid cpu_family: {raw!r}")
    return " ".join(raw.strip().lower().split())


def nearest_rank_percentile(values: list[float], p: float) -> float:
    if not values:
        raise ValidationError("malformed_input", "percentile requires non-empty samples")
    if not (0.0 < p <= 1.0):
        raise ValidationError("malformed_input", f"percentile p must be in (0, 1], got {p!r}")
    ordered = sorted(values)
    idx = max(0, min(len(ordered) - 1, math.ceil(p * len(ordered)) - 1))
    return ordered[idx]


def nearest_rank_p50(values: list[float]) -> float:
    return nearest_rank_percentile(values, 0.50)


def nearest_rank_p95(values: list[float]) -> float:
    return nearest_rank_percentile(values, 0.95)


def geometric_mean(ratios: list[float]) -> float:
    if not ratios:
        raise ValidationError("malformed_input", "geometric_mean requires non-empty ratios")
    log_sum = 0.0
    for idx, val in enumerate(ratios):
        if isinstance(val, bool) or not isinstance(val, (int, float)) or not math.isfinite(val):
            raise ValidationError("malformed_input", f"geometric_mean[{idx}]: non-finite value {val!r}")
        if val <= 0.0:
            raise ValidationError("non_positive_sample", f"geometric_mean[{idx}]: value must be > 0, got {val!r}")
        log_sum += math.log(float(val))
    return math.exp(log_sum / len(ratios))


def _fast_sorted_p50(sorted_vals: list[float]) -> float:
    idx = max(0, math.ceil(0.50 * len(sorted_vals)) - 1)
    return sorted_vals[idx]


def _fast_sorted_p95(sorted_vals: list[float]) -> float:
    idx = max(0, math.ceil(0.95 * len(sorted_vals)) - 1)
    return sorted_vals[idx]


def bootstrap_ci95(
    values: list[float],
    stat_kind: str = "p50",
    *,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
) -> tuple[float, float]:
    """Deterministic seeded percentile bootstrap 95% confidence interval."""
    if not values:
        raise ValidationError("malformed_input", "bootstrap requires non-empty values")
    if not isinstance(resamples, int) or resamples < 100:
        raise ValidationError("malformed_input", f"resamples must be integer >= 100, got {resamples!r}")
    if len(values) == 1:
        return float(values[0]), float(values[0])

    rng = random.Random(seed)
    n = len(values)
    stats_out: list[float] = []

    if stat_kind == "p50":
        p50_idx = max(0, math.ceil(0.50 * n) - 1)
        for _ in range(resamples):
            draw = [values[rng.randrange(n)] for _ in range(n)]
            draw.sort()
            stats_out.append(draw[p50_idx])
    elif stat_kind == "p95":
        p95_idx = max(0, math.ceil(0.95 * n) - 1)
        for _ in range(resamples):
            draw = [values[rng.randrange(n)] for _ in range(n)]
            draw.sort()
            stats_out.append(draw[p95_idx])
    elif stat_kind == "mean":
        inv_n = 1.0 / n
        for _ in range(resamples):
            total = 0.0
            for _ in range(n):
                total += values[rng.randrange(n)]
            stats_out.append(total * inv_n)
    elif stat_kind == "geomean":
        logs = [math.log(v) for v in values]
        inv_n = 1.0 / n
        for _ in range(resamples):
            total = 0.0
            for _ in range(n):
                total += logs[rng.randrange(n)]
            stats_out.append(math.exp(total * inv_n))
    else:
        raise ValidationError("malformed_input", f"unsupported bootstrap stat_kind: {stat_kind!r}")

    stats_out.sort()
    lo_idx = max(0, int(math.floor(0.025 * resamples)))
    hi_idx = min(resamples - 1, int(math.ceil(0.975 * resamples)) - 1)
    return stats_out[lo_idx], stats_out[hi_idx]


def validate_positive_samples(values: Any, *, label: str) -> list[float]:
    if not isinstance(values, list) or not values:
        raise ValidationError("malformed_input", f"{label}: samples must be a non-empty list")
    cleaned: list[float] = []
    for idx, raw in enumerate(values):
        if isinstance(raw, bool) or not isinstance(raw, (int, float)):
            raise ValidationError("malformed_input", f"{label}[{idx}]: expected number, got {raw!r}")
        fval = float(raw)
        if not math.isfinite(fval):
            raise ValidationError("malformed_input", f"{label}[{idx}]: non-finite number {raw!r}")
        if fval <= 0.0:
            raise ValidationError("non_positive_sample", f"{label}[{idx}]: value must be > 0, got {raw!r}")
        cleaned.append(fval)
    return cleaned


def validate_non_negative_samples(values: Any, *, label: str) -> list[float]:
    if not isinstance(values, list) or not values:
        raise ValidationError("malformed_input", f"{label}: samples must be a non-empty list")
    cleaned: list[float] = []
    for idx, raw in enumerate(values):
        if isinstance(raw, bool) or not isinstance(raw, (int, float)):
            raise ValidationError("malformed_input", f"{label}[{idx}]: expected number, got {raw!r}")
        fval = float(raw)
        if not math.isfinite(fval):
            raise ValidationError("malformed_input", f"{label}[{idx}]: non-finite number {raw!r}")
        if fval < 0.0:
            raise ValidationError("non_positive_sample", f"{label}[{idx}]: value must be >= 0, got {raw!r}")
        cleaned.append(fval)
    return cleaned


def validate_counts(raw_counts: Any, *, label: str) -> dict[str, float]:
    if raw_counts is None:
        return {}
    if not isinstance(raw_counts, dict):
        raise ValidationError("malformed_input", f"{label}.counts: expected JSON object")
    out: dict[str, float] = {}
    for k, v in raw_counts.items():
        if not isinstance(k, str) or not k.strip():
            raise ValidationError("malformed_input", f"{label}.counts: invalid key {k!r}")
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            raise ValidationError("malformed_input", f"{label}.counts[{k!r}]: expected number, got {v!r}")
        fv = float(v)
        if not math.isfinite(fv):
            raise ValidationError("malformed_input", f"{label}.counts[{k!r}]: non-finite {v!r}")
        if fv < 0.0:
            raise ValidationError("negative_count", f"{label}.counts[{k!r}]: negative count {v!r}")
        out[k] = fv
    return out


def _check_count_constraints(
    counts: dict[str, float],
    constraints: tuple[CountConstraint, ...],
) -> tuple[str, list[dict[str, Any]]]:
    checks: list[dict[str, Any]] = []
    has_fail = False
    for c in constraints:
        if c.metric not in counts:
            has_fail = True
            checks.append({
                "metric": c.metric,
                "op": c.op,
                "limit": c.limit,
                "observed": None,
                "passed": False,
                "reason": f"missing required structural counter '{c.metric}'",
            })
            continue
        obs = counts[c.metric]
        if c.op == "eq":
            ok = obs == c.limit
        elif c.op == "le":
            ok = obs <= c.limit
        elif c.op == "ge":
            ok = obs >= c.limit
        elif c.op == "lt":
            ok = obs < c.limit
        else:
            raise ValidationError("malformed_input", f"unknown constraint op {c.op!r}")
        if not ok:
            has_fail = True
        checks.append({
            "metric": c.metric,
            "op": c.op,
            "limit": c.limit,
            "observed": obs,
            "passed": ok,
            "reason": "ok" if ok else f"{c.metric}={obs} violates {c.op} {c.limit} ({c.description})",
        })
    return ("fail" if has_fail else "pass"), checks


def _adjudicate_upper_ci(
    ci_low: float,
    ci_high: float,
    upper: float,
    *,
    strict: bool = False,
    lower_bound: float | None = None,
) -> tuple[str, bool, str]:
    improvement = lower_bound is not None and ci_high < lower_bound
    if strict:
        if ci_low >= upper:
            return "fail", False, f"ci95_low ({ci_low:.6f}) >= limit ({upper:.6f})"
        if ci_high < upper:
            return "pass", improvement, f"ci95_high ({ci_high:.6f}) < limit ({upper:.6f})"
        return "inconclusive", False, f"ci95 [{ci_low:.6f}, {ci_high:.6f}] straddles strict limit ({upper:.6f})"
    if ci_low > upper:
        return "fail", False, f"ci95_low ({ci_low:.6f}) > limit ({upper:.6f})"
    if ci_high <= upper:
        note = "improvement detected" if improvement else "within budget"
        return "pass", improvement, f"ci95_high ({ci_high:.6f}) <= limit ({upper:.6f}) ({note})"
    return "inconclusive", False, f"ci95 [{ci_low:.6f}, {ci_high:.6f}] straddles limit ({upper:.6f})"


def _adjudicate_lower_ci(
    ci_low: float,
    ci_high: float,
    minimum: float,
) -> tuple[str, str]:
    if ci_high < minimum:
        return "fail", f"ci95_high ({ci_high:.6f}) < min ({minimum:.6f})"
    if ci_low >= minimum:
        return "pass", f"ci95_low ({ci_low:.6f}) >= min ({minimum:.6f})"
    return "inconclusive", f"ci95 [{ci_low:.6f}, {ci_high:.6f}] straddles min ({minimum:.6f})"


def _combine_verdicts(verdicts: list[str]) -> str:
    if not verdicts:
        return "pending"
    if "fail" in verdicts:
        return "fail"
    if "inconclusive" in verdicts:
        return "inconclusive"
    if "pending" in verdicts:
        return "pending"
    return "pass"


def _validate_record(record: Any, role: str) -> dict[str, Any]:
    if not isinstance(record, dict):
        raise ValidationError("malformed_input", f"{role}: root must be a JSON object")
    benchmarks = record.get("benchmarks")
    if not isinstance(benchmarks, dict) or not benchmarks:
        raise ValidationError("malformed_input", f"{role}: 'benchmarks' must be a non-empty object")
    arch = normalize_arch(record.get("architecture"))
    cpu_family = normalize_cpu_family(record.get("cpu_family"))
    fixture_sha = record.get("fixture_sha256")
    if not isinstance(fixture_sha, str) or not fixture_sha.strip():
        raise ValidationError("malformed_input", f"{role}: missing or invalid 'fixture_sha256'")
    return {
        "architecture": arch,
        "cpu_family": cpu_family,
        "fixture_sha256": fixture_sha.strip(),
        "os": str(record.get("os", "")).strip().lower() or None,
        "revision": str(record.get("revision", "")).strip() or None,
        "device_id": str(record.get("device_id", "")).strip() or None,
        "benchmarks": benchmarks,
    }


def _evaluate_paired_ratio(
    bench_id: str,
    spec: BudgetSpec,
    b_entry: dict[str, Any],
    c_entry: dict[str, Any],
    *,
    resamples: int,
    seed: int,
    csv_rows: list[dict[str, Any]],
) -> dict[str, Any]:
    b_samples = validate_positive_samples(b_entry.get("samples"), label=f"baseline.{bench_id}")
    c_samples = validate_positive_samples(c_entry.get("samples"), label=f"candidate.{bench_id}")
    if len(b_samples) != len(c_samples):
        raise ValidationError(
            "malformed_input",
            f"{bench_id}: paired sample length mismatch (baseline={len(b_samples)}, candidate={len(c_samples)})",
        )
    ratios = [c / b for b, c in zip(b_samples, c_samples, strict=True)]
    b_p50 = nearest_rank_p50(b_samples)
    c_p50 = nearest_rank_p50(c_samples)
    b_p95 = nearest_rank_p95(b_samples)
    c_p95 = nearest_rank_p95(c_samples)
    ratio_p50 = nearest_rank_p50(ratios)
    ratio_p95 = nearest_rank_p95(ratios)
    gmean = geometric_mean(ratios)

    upper = spec.median_ratio_upper if spec.median_ratio_upper is not None else 1.05
    eff_upper = upper
    if spec.median_abs_allowance > 0.0 and b_p50 > 0.0:
        eff_upper = max(upper, (b_p50 + spec.median_abs_allowance) / b_p50)

    ci_lo, ci_hi = bootstrap_ci95(ratios, "p50", resamples=resamples, seed=seed)
    med_verdict, improvement, med_reason = _adjudicate_upper_ci(
        ci_lo, ci_hi, eff_upper, lower_bound=spec.lower_bound
    )

    sub_verdicts = [med_verdict]
    reasons = [f"p50: {med_reason}"]
    p95_details: dict[str, Any] | None = None

    if spec.p95_ratio_upper is not None:
        eff_p95_upper = spec.p95_ratio_upper
        if spec.p95_abs_allowance > 0.0 and b_p95 > 0.0:
            eff_p95_upper = max(spec.p95_ratio_upper, (b_p95 + spec.p95_abs_allowance) / b_p95)
        p95_ci_lo, p95_ci_hi = bootstrap_ci95(ratios, "p95", resamples=resamples, seed=seed + 101)
        p95_verdict, _, p95_reason = _adjudicate_upper_ci(p95_ci_lo, p95_ci_hi, eff_p95_upper)
        sub_verdicts.append(p95_verdict)
        reasons.append(f"p95: {p95_reason}")
        p95_details = {
            "p95_ratio": ratio_p95,
            "p95_ci95": [p95_ci_lo, p95_ci_hi],
            "effective_p95_upper": eff_p95_upper,
            "verdict": p95_verdict,
        }

    count_checks: list[dict[str, Any]] = []
    if spec.count_gates:
        counts = validate_counts(c_entry.get("counts"), label=f"candidate.{bench_id}")
        c_verdict, count_checks = _check_count_constraints(counts, spec.count_gates)
        sub_verdicts.append(c_verdict)
        if c_verdict != "pass":
            reasons.append("structural count gate failed")

    unit = str(c_entry.get("unit") or b_entry.get("unit") or spec.unit)
    for idx, (bv, cv, rv) in enumerate(zip(b_samples, c_samples, ratios, strict=True)):
        csv_rows.append({
            "benchmark_id": bench_id,
            "budget_id": spec.id,
            "pair_index": idx,
            "baseline_value": bv,
            "candidate_value": cv,
            "paired_ratio": rv,
            "paired_delta": cv - bv,
            "unit": unit,
        })

    return {
        "id": bench_id,
        "budget_id": spec.id,
        "budget_name": spec.name,
        "gate": spec.gate,
        "eval_mode": spec.eval_mode,
        "unit": unit,
        "n_pairs": len(ratios),
        "baseline_p50": b_p50,
        "candidate_p50": c_p50,
        "baseline_p95": b_p95,
        "candidate_p95": c_p95,
        "paired_ratio_p50": ratio_p50,
        "paired_ratio_p95": ratio_p95,
        "geometric_mean": gmean,
        "ci95_low": ci_lo,
        "ci95_high": ci_hi,
        "effective_upper_bound": eff_upper,
        "p95_gate": p95_details,
        "count_checks": count_checks,
        "improvement_detected": improvement,
        "verdict": _combine_verdicts(sub_verdicts),
        "reason": "; ".join(reasons),
        "resamples": resamples,
        "seed": seed,
    }


def _evaluate_paired_delta(
    bench_id: str,
    spec: BudgetSpec,
    b_entry: dict[str, Any],
    c_entry: dict[str, Any],
    *,
    resamples: int,
    seed: int,
    csv_rows: list[dict[str, Any]],
) -> dict[str, Any]:
    b_samples = validate_positive_samples(b_entry.get("samples"), label=f"baseline.{bench_id}")
    c_samples = validate_positive_samples(c_entry.get("samples"), label=f"candidate.{bench_id}")
    if len(b_samples) != len(c_samples):
        raise ValidationError(
            "malformed_input",
            f"{bench_id}: paired sample length mismatch (baseline={len(b_samples)}, candidate={len(c_samples)})",
        )
    deltas = [c - b for b, c in zip(b_samples, c_samples, strict=True)]
    ratios = [c / b for b, c in zip(b_samples, c_samples, strict=True)]
    b_p50 = nearest_rank_p50(b_samples)
    c_p50 = nearest_rank_p50(c_samples)
    b_p95 = nearest_rank_p95(b_samples)
    c_p95 = nearest_rank_p95(c_samples)

    sub_verdicts: list[str] = []
    reasons: list[str] = []
    ci_lo = 0.0
    ci_hi = 0.0
    p95_details: dict[str, Any] | None = None

    if spec.median_delta_upper is not None:
        ci_lo, ci_hi = bootstrap_ci95(deltas, "p50", resamples=resamples, seed=seed)
        v, _, r = _adjudicate_upper_ci(ci_lo, ci_hi, spec.median_delta_upper)
        sub_verdicts.append(v)
        reasons.append(f"p50_delta: {r}")

    if spec.p95_delta_upper is not None:
        p95_lo, p95_hi = bootstrap_ci95(deltas, "p95", resamples=resamples, seed=seed + 101)
        if spec.median_delta_upper is None:
            ci_lo, ci_hi = p95_lo, p95_hi
        v, _, r = _adjudicate_upper_ci(p95_lo, p95_hi, spec.p95_delta_upper)
        sub_verdicts.append(v)
        reasons.append(f"p95_delta: {r}")
        p95_details = {
            "p95_delta": nearest_rank_p95(deltas),
            "p95_ci95": [p95_lo, p95_hi],
            "limit": spec.p95_delta_upper,
            "verdict": v,
        }

    count_checks: list[dict[str, Any]] = []
    if spec.count_gates:
        counts = validate_counts(c_entry.get("counts"), label=f"candidate.{bench_id}")
        c_verdict, count_checks = _check_count_constraints(counts, spec.count_gates)
        sub_verdicts.append(c_verdict)
        if c_verdict != "pass":
            reasons.append("structural count gate failed")

    unit = str(c_entry.get("unit") or b_entry.get("unit") or spec.unit)
    for idx, (bv, cv, rv, dv) in enumerate(zip(b_samples, c_samples, ratios, deltas, strict=True)):
        csv_rows.append({
            "benchmark_id": bench_id,
            "budget_id": spec.id,
            "pair_index": idx,
            "baseline_value": bv,
            "candidate_value": cv,
            "paired_ratio": rv,
            "paired_delta": dv,
            "unit": unit,
        })

    return {
        "id": bench_id,
        "budget_id": spec.id,
        "budget_name": spec.name,
        "gate": spec.gate,
        "eval_mode": spec.eval_mode,
        "unit": unit,
        "n_pairs": len(deltas),
        "baseline_p50": b_p50,
        "candidate_p50": c_p50,
        "baseline_p95": b_p95,
        "candidate_p95": c_p95,
        "paired_delta_p50": nearest_rank_p50(deltas),
        "paired_delta_p95": nearest_rank_p95(deltas),
        "geometric_mean": geometric_mean(ratios),
        "ci95_low": ci_lo,
        "ci95_high": ci_hi,
        "p95_gate": p95_details,
        "count_checks": count_checks,
        "verdict": _combine_verdicts(sub_verdicts),
        "reason": "; ".join(reasons),
        "resamples": resamples,
        "seed": seed,
    }


def _evaluate_geomean(
    bench_id: str,
    spec: BudgetSpec,
    b_entry: dict[str, Any],
    c_entry: dict[str, Any],
    *,
    resamples: int,
    seed: int,
    csv_rows: list[dict[str, Any]],
) -> dict[str, Any]:
    """Evaluate multi-kernel geometric mean budget (e.g., B08 Agni vs NDK Clang)."""
    b_kernels = b_entry.get("kernels")
    c_kernels = c_entry.get("kernels")
    if isinstance(b_kernels, dict) and isinstance(c_kernels, dict):
        if not c_kernels:
            raise ValidationError("malformed_input", f"candidate.{bench_id}.kernels must be non-empty")
        kernel_names = sorted(c_kernels.keys())
        kernel_ratios: list[float] = []
        neon_ratios: list[float] = []
        flagged_kernels: list[dict[str, Any]] = []
        per_kernel: list[dict[str, Any]] = []

        for k_idx, kname in enumerate(kernel_names):
            if kname not in b_kernels:
                return {
                    "id": bench_id,
                    "budget_id": spec.id,
                    "budget_name": spec.name,
                    "gate": spec.gate,
                    "eval_mode": spec.eval_mode,
                    "unit": spec.unit,
                    "verdict": "pending",
                    "reason": f"missing_baseline: kernel '{kname}' missing from baseline",
                }
            bs = validate_positive_samples(b_kernels[kname], label=f"baseline.{bench_id}.{kname}")
            cs = validate_positive_samples(c_kernels[kname], label=f"candidate.{bench_id}.{kname}")
            bp50 = nearest_rank_p50(bs)
            cp50 = nearest_rank_p50(cs)
            kr = cp50 / bp50
            kernel_ratios.append(kr)
            is_neon = "neon" in kname.lower() or "simd" in kname.lower()
            if is_neon:
                neon_ratios.append(kr)
            flagged = spec.individual_flag_ratio is not None and kr > spec.individual_flag_ratio
            k_info = {
                "kernel": kname,
                "baseline_p50": bp50,
                "candidate_p50": cp50,
                "ratio": kr,
                "is_neon": is_neon,
                "flagged_gt_threshold": flagged,
            }
            per_kernel.append(k_info)
            if flagged:
                flagged_kernels.append(k_info)
            csv_rows.append({
                "benchmark_id": f"{bench_id}:{kname}",
                "budget_id": spec.id,
                "pair_index": k_idx,
                "baseline_value": bp50,
                "candidate_value": cp50,
                "paired_ratio": kr,
                "paired_delta": cp50 - bp50,
                "unit": spec.unit,
            })

        gmean = geometric_mean(kernel_ratios)
        ci_lo, ci_hi = bootstrap_ci95(kernel_ratios, "geomean", resamples=resamples, seed=seed)
        upper = spec.geomean_upper if spec.geomean_upper is not None else 1.15
        verdict, improvement, reason = _adjudicate_upper_ci(ci_lo, ci_hi, upper, lower_bound=spec.lower_bound)

        sub_verdicts = [verdict]
        reasons = [f"geomean={gmean:.4f}: {reason}"]
        neon_summary: dict[str, Any] | None = None
        if neon_ratios and spec.neon_geomean_upper is not None:
            ng = geometric_mean(neon_ratios)
            nlo, nhi = bootstrap_ci95(neon_ratios, "geomean", resamples=resamples, seed=seed + 202)
            nv, _, nr = _adjudicate_upper_ci(nlo, nhi, spec.neon_geomean_upper)
            sub_verdicts.append(nv)
            reasons.append(f"neon_geomean={ng:.4f}: {nr}")
            neon_summary = {"geomean": ng, "ci95": [nlo, nhi], "upper": spec.neon_geomean_upper, "verdict": nv}

        return {
            "id": bench_id,
            "budget_id": spec.id,
            "budget_name": spec.name,
            "gate": spec.gate,
            "eval_mode": spec.eval_mode,
            "unit": spec.unit,
            "n_kernels": len(kernel_ratios),
            "geometric_mean": gmean,
            "ci95_low": ci_lo,
            "ci95_high": ci_hi,
            "effective_upper_bound": upper,
            "neon": neon_summary,
            "flagged_kernels": flagged_kernels,
            "per_kernel": per_kernel,
            "improvement_detected": improvement,
            "verdict": _combine_verdicts(sub_verdicts),
            "reason": "; ".join(reasons),
            "resamples": resamples,
            "seed": seed,
        }

    # Fallback: flat paired samples list treated via geometric mean of ratios
    b_samples = validate_positive_samples(b_entry.get("samples"), label=f"baseline.{bench_id}")
    c_samples = validate_positive_samples(c_entry.get("samples"), label=f"candidate.{bench_id}")
    if len(b_samples) != len(c_samples):
        raise ValidationError("malformed_input", f"{bench_id}: paired sample length mismatch")
    ratios = [c / b for b, c in zip(b_samples, c_samples, strict=True)]
    gmean = geometric_mean(ratios)
    ci_lo, ci_hi = bootstrap_ci95(ratios, "geomean", resamples=resamples, seed=seed)
    upper = spec.geomean_upper if spec.geomean_upper is not None else 1.15
    verdict, improvement, reason = _adjudicate_upper_ci(ci_lo, ci_hi, upper, lower_bound=spec.lower_bound)
    for idx, (bv, cv, rv) in enumerate(zip(b_samples, c_samples, ratios, strict=True)):
        csv_rows.append({
            "benchmark_id": bench_id,
            "budget_id": spec.id,
            "pair_index": idx,
            "baseline_value": bv,
            "candidate_value": cv,
            "paired_ratio": rv,
            "paired_delta": cv - bv,
            "unit": spec.unit,
        })
    return {
        "id": bench_id,
        "budget_id": spec.id,
        "budget_name": spec.name,
        "gate": spec.gate,
        "eval_mode": spec.eval_mode,
        "unit": spec.unit,
        "n_pairs": len(ratios),
        "geometric_mean": gmean,
        "ci95_low": ci_lo,
        "ci95_high": ci_hi,
        "effective_upper_bound": upper,
        "improvement_detected": improvement,
        "verdict": verdict,
        "reason": reason,
        "resamples": resamples,
        "seed": seed,
    }


def _evaluate_absolute_or_count(
    bench_id: str,
    spec: BudgetSpec,
    c_entry: dict[str, Any],
    *,
    resamples: int,
    seed: int,
    csv_rows: list[dict[str, Any]],
) -> dict[str, Any]:
    sub_verdicts: list[str] = []
    reasons: list[str] = []
    threshold_results: list[dict[str, Any]] = []
    metrics_map = c_entry.get("metrics") if isinstance(c_entry.get("metrics"), dict) else {}

    for t_idx, tc in enumerate(spec.thresholds):
        if tc.metric == "primary":
            raw_vals = c_entry.get("samples")
        else:
            raw_vals = metrics_map.get(tc.metric, c_entry.get(tc.metric))

        if raw_vals is None:
            sub_verdicts.append("pending")
            reasons.append(f"{tc.metric}: missing metric data")
            threshold_results.append({
                "metric": tc.metric,
                "stat": tc.stat,
                "op": tc.op,
                "limit": tc.limit,
                "verdict": "pending",
                "reason": "missing metric data",
            })
            continue

        if tc.stat == "value":
            if isinstance(raw_vals, list):
                vals = validate_non_negative_samples(raw_vals, label=f"candidate.{bench_id}.{tc.metric}")
                obs = sum(vals) / len(vals)
            else:
                if isinstance(raw_vals, bool) or not isinstance(raw_vals, (int, float)) or not math.isfinite(raw_vals):
                    raise ValidationError("malformed_input", f"candidate.{bench_id}.{tc.metric}: invalid number {raw_vals!r}")
                obs = float(raw_vals)
                if obs < 0.0:
                    raise ValidationError("non_positive_sample", f"candidate.{bench_id}.{tc.metric}: negative value {raw_vals!r}")
            if tc.op == "ge":
                ok = obs >= tc.limit
            elif tc.op == "le":
                ok = obs <= tc.limit
            elif tc.op == "lt":
                ok = obs < tc.limit
            else:
                raise ValidationError("malformed_input", f"unsupported op {tc.op!r}")
            v = "pass" if ok else "fail"
            r = f"{tc.metric}={obs:.4f} ({'ok' if ok else 'violates ' + tc.op + ' ' + str(tc.limit)})"
            sub_verdicts.append(v)
            reasons.append(r)
            threshold_results.append({
                "metric": tc.metric,
                "stat": tc.stat,
                "op": tc.op,
                "limit": tc.limit,
                "observed": obs,
                "verdict": v,
                "reason": r,
            })
            continue

        # Sampled statistic with bootstrap 95% CI
        if tc.unit == "%":
            vals = validate_non_negative_samples(raw_vals, label=f"candidate.{bench_id}.{tc.metric}")
        else:
            vals = validate_positive_samples(raw_vals, label=f"candidate.{bench_id}.{tc.metric}")

        if tc.stat == "p50":
            obs = nearest_rank_p50(vals)
        elif tc.stat == "p95":
            obs = nearest_rank_p95(vals)
        elif tc.stat == "mean":
            obs = sum(vals) / len(vals)
        else:
            raise ValidationError("malformed_input", f"unsupported stat {tc.stat!r}")

        ci_lo, ci_hi = bootstrap_ci95(vals, tc.stat, resamples=resamples, seed=seed + t_idx * 17)
        if tc.op == "le":
            v, _, r = _adjudicate_upper_ci(ci_lo, ci_hi, tc.limit, strict=False)
        elif tc.op == "lt":
            v, _, r = _adjudicate_upper_ci(ci_lo, ci_hi, tc.limit, strict=True)
        elif tc.op == "ge":
            v, r = _adjudicate_lower_ci(ci_lo, ci_hi, tc.limit)
        else:
            raise ValidationError("malformed_input", f"unsupported op {tc.op!r}")

        sub_verdicts.append(v)
        reasons.append(f"{tc.metric}.{tc.stat}={obs:.4f}: {r}")
        threshold_results.append({
            "metric": tc.metric,
            "stat": tc.stat,
            "op": tc.op,
            "limit": tc.limit,
            "unit": tc.unit,
            "observed": obs,
            "ci95_low": ci_lo,
            "ci95_high": ci_hi,
            "n_samples": len(vals),
            "verdict": v,
            "reason": r,
        })
        for idx, cv in enumerate(vals):
            csv_rows.append({
                "benchmark_id": f"{bench_id}:{tc.metric}" if tc.metric != "primary" else bench_id,
                "budget_id": spec.id,
                "pair_index": idx,
                "baseline_value": "",
                "candidate_value": cv,
                "paired_ratio": "",
                "paired_delta": "",
                "unit": tc.unit,
            })

    count_checks: list[dict[str, Any]] = []
    if spec.count_gates:
        counts = validate_counts(c_entry.get("counts"), label=f"candidate.{bench_id}")
        c_verdict, count_checks = _check_count_constraints(counts, spec.count_gates)
        sub_verdicts.append(c_verdict)
        if c_verdict != "pass":
            reasons.append("structural count gate failed")

    return {
        "id": bench_id,
        "budget_id": spec.id,
        "budget_name": spec.name,
        "gate": spec.gate,
        "eval_mode": spec.eval_mode,
        "unit": str(c_entry.get("unit") or spec.unit),
        "thresholds": threshold_results,
        "count_checks": count_checks,
        "verdict": _combine_verdicts(sub_verdicts),
        "reason": "; ".join(reasons) if reasons else "all checks passed",
        "resamples": resamples,
        "seed": seed,
    }


def compare_records(
    baseline: dict[str, Any] | None,
    candidate: dict[str, Any],
    *,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
    budgets: dict[str, BudgetSpec] | None = None,
) -> dict[str, Any]:
    """Validate and adjudicate baseline vs candidate records across B01-B22."""
    c_norm = _validate_record(candidate, "candidate")
    b_norm = _validate_record(baseline, "baseline") if baseline is not None else None

    if b_norm is not None:
        if b_norm["cpu_family"] != c_norm["cpu_family"]:
            raise ValidationError(
                "cpu_family_mismatch",
                f"CPU family mismatch: baseline={b_norm['cpu_family']!r} vs candidate={c_norm['cpu_family']!r}",
            )
        if b_norm["architecture"] != c_norm["architecture"]:
            raise ValidationError(
                "architecture_mismatch",
                f"architecture mismatch: baseline={b_norm['architecture']!r} vs candidate={c_norm['architecture']!r}",
            )
        if b_norm["fixture_sha256"] != c_norm["fixture_sha256"]:
            raise ValidationError(
                "fixture_hash_mismatch",
                f"fixture hash mismatch: baseline={b_norm['fixture_sha256']!r} vs candidate={c_norm['fixture_sha256']!r}",
            )

    rules = budgets if budgets is not None else BUDGETS
    b_map = b_norm["benchmarks"] if b_norm is not None else {}
    c_map = c_norm["benchmarks"]

    results: list[dict[str, Any]] = []
    csv_rows: list[dict[str, Any]] = []

    for offset, bench_id in enumerate(sorted(c_map.keys())):
        c_entry = c_map[bench_id]
        if not isinstance(c_entry, dict):
            raise ValidationError("malformed_input", f"candidate.{bench_id}: entry must be an object")

        # Entry-level CPU family / architecture / fixture checks if specified
        b_entry = b_map.get(bench_id) if isinstance(b_map, dict) else None
        if b_entry is not None:
            if not isinstance(b_entry, dict):
                raise ValidationError("malformed_input", f"baseline.{bench_id}: entry must be an object")
            if "cpu_family" in b_entry and "cpu_family" in c_entry:
                if normalize_cpu_family(b_entry["cpu_family"]) != normalize_cpu_family(c_entry["cpu_family"]):
                    raise ValidationError("cpu_family_mismatch", f"{bench_id}: per-entry CPU family mismatch")
            if "architecture" in b_entry and "architecture" in c_entry:
                if normalize_arch(b_entry["architecture"]) != normalize_arch(c_entry["architecture"]):
                    raise ValidationError("architecture_mismatch", f"{bench_id}: per-entry architecture mismatch")
            if "fixture_sha256" in b_entry and "fixture_sha256" in c_entry:
                if str(b_entry["fixture_sha256"]).strip() != str(c_entry["fixture_sha256"]).strip():
                    raise ValidationError("fixture_hash_mismatch", f"{bench_id}: per-entry fixture hash mismatch")

        budget_id_raw = c_entry.get("budget_id") or (b_entry.get("budget_id") if isinstance(b_entry, dict) else None)
        if budget_id_raw is None:
            prefix = bench_id.split("-", 1)[0].split("_", 1)[0].upper()
            budget_id_raw = prefix if prefix in rules else None
        if not isinstance(budget_id_raw, str) or budget_id_raw.upper() not in rules:
            raise ValidationError(
                "unknown_budget",
                f"{bench_id}: unknown or missing budget_id {budget_id_raw!r} (expected B01..B22)",
            )
        spec = rules[budget_id_raw.upper()]
        entry_seed = seed + offset * 1009

        if spec.requires_baseline and b_entry is None:
            # Validate candidate samples even when baseline is missing so malformed candidate data is never hidden
            if spec.eval_mode in ("paired_ratio", "paired_delta"):
                validate_positive_samples(c_entry.get("samples"), label=f"candidate.{bench_id}")
            elif spec.eval_mode == "geomean" and isinstance(c_entry.get("kernels"), dict):
                for kname, kvals in c_entry["kernels"].items():
                    validate_positive_samples(kvals, label=f"candidate.{bench_id}.{kname}")
            elif spec.eval_mode == "geomean":
                validate_positive_samples(c_entry.get("samples"), label=f"candidate.{bench_id}")
            results.append({
                "id": bench_id,
                "budget_id": spec.id,
                "budget_name": spec.name,
                "gate": spec.gate,
                "eval_mode": spec.eval_mode,
                "unit": str(c_entry.get("unit") or spec.unit),
                "verdict": "pending",
                "reason": f"missing_baseline: no baseline data for {bench_id}",
            })
            continue

        if spec.eval_mode == "paired_ratio":
            assert b_entry is not None
            res = _evaluate_paired_ratio(
                bench_id, spec, b_entry, c_entry, resamples=resamples, seed=entry_seed, csv_rows=csv_rows
            )
        elif spec.eval_mode == "paired_delta":
            assert b_entry is not None
            res = _evaluate_paired_delta(
                bench_id, spec, b_entry, c_entry, resamples=resamples, seed=entry_seed, csv_rows=csv_rows
            )
        elif spec.eval_mode == "geomean":
            assert b_entry is not None
            res = _evaluate_geomean(
                bench_id, spec, b_entry, c_entry, resamples=resamples, seed=entry_seed, csv_rows=csv_rows
            )
        else:
            res = _evaluate_absolute_or_count(
                bench_id, spec, c_entry, resamples=resamples, seed=entry_seed, csv_rows=csv_rows
            )

        results.append(res)

    overall = _combine_verdicts([r["verdict"] for r in results])
    return {
        "schema_version": SCHEMA_VERSION,
        "format": SCHEMA_FORMAT,
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "architecture": c_norm["architecture"],
        "cpu_family": c_norm["cpu_family"],
        "fixture_sha256": c_norm["fixture_sha256"],
        "baseline_revision": b_norm["revision"] if b_norm else None,
        "candidate_revision": c_norm["revision"],
        "settings": {
            "resamples": resamples,
            "seed": seed,
            "budget_count": len(rules),
        },
        "overall_verdict": overall,
        "summary": {
            "total": len(results),
            "pass": sum(1 for r in results if r["verdict"] == "pass"),
            "fail": sum(1 for r in results if r["verdict"] == "fail"),
            "inconclusive": sum(1 for r in results if r["verdict"] == "inconclusive"),
            "pending": sum(1 for r in results if r["verdict"] == "pending"),
        },
        "results": results,
        "_samples_rows": csv_rows,
    }


def load_csv_record(path: Path, role: str) -> dict[str, Any]:
    """Ingest a benchmark CSV file into the normalized comparator record schema."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ValidationError("malformed_input", f"failed to read {role} CSV {path}: {exc}") from exc

    reader = csv.DictReader(text.splitlines())
    required_cols = {"benchmark_id", "budget_id", "value", "architecture", "cpu_family", "fixture_sha256"}
    if not reader.fieldnames or not required_cols.issubset(set(reader.fieldnames)):
        raise ValidationError(
            "malformed_input",
            f"{role} CSV {path}: missing required columns {sorted(required_cols)}",
        )

    arch: str | None = None
    cpu_family: str | None = None
    fixture_sha: str | None = None
    benchmarks: dict[str, dict[str, Any]] = {}
    row_count = 0

    for line_no, row in enumerate(reader, start=2):
        row_count += 1
        r_arch = normalize_arch(row.get("architecture"))
        r_cpu = normalize_cpu_family(row.get("cpu_family"))
        r_fix = (row.get("fixture_sha256") or "").strip()
        if not r_fix:
            raise ValidationError("malformed_input", f"{role} CSV line {line_no}: empty fixture_sha256")
        if arch is None:
            arch, cpu_family, fixture_sha = r_arch, r_cpu, r_fix
        else:
            if r_arch != arch:
                raise ValidationError("architecture_mismatch", f"{role} CSV line {line_no}: mixed architectures")
            if r_cpu != cpu_family:
                raise ValidationError("cpu_family_mismatch", f"{role} CSV line {line_no}: mixed cpu_family")
            if r_fix != fixture_sha:
                raise ValidationError("fixture_hash_mismatch", f"{role} CSV line {line_no}: mixed fixture_sha256")

        bid = (row.get("benchmark_id") or "").strip()
        budget_id = (row.get("budget_id") or "").strip()
        if not bid or not budget_id:
            raise ValidationError("malformed_input", f"{role} CSV line {line_no}: missing benchmark_id/budget_id")
        try:
            val = float(row["value"])
        except (TypeError, ValueError) as exc:
            raise ValidationError("malformed_input", f"{role} CSV line {line_no}: invalid float {row.get('value')!r}") from exc

        entry = benchmarks.setdefault(
            bid,
            {"budget_id": budget_id, "unit": (row.get("unit") or "ms").strip() or "ms", "samples": []},
        )
        metric = (row.get("metric") or "").strip()
        kernel = (row.get("kernel") or "").strip()
        if kernel:
            entry.setdefault("kernels", {}).setdefault(kernel, []).append(val)
        elif metric.startswith("count:"):
            entry.setdefault("counts", {})[metric.removeprefix("count:")] = val
        elif metric and metric != "primary":
            entry.setdefault("metrics", {}).setdefault(metric, []).append(val)
        else:
            entry["samples"].append(val)

    if row_count == 0:
        raise ValidationError("malformed_input", f"{role} CSV {path}: contains zero data rows")

    return {
        "architecture": arch,
        "cpu_family": cpu_family,
        "fixture_sha256": fixture_sha,
        "benchmarks": benchmarks,
    }


def load_record_file(path: Path | None, role: str) -> dict[str, Any] | None:
    if path is None:
        if role == "baseline":
            return None
        raise ValidationError("malformed_input", "candidate path is required")
    if not path.is_file():
        if role == "baseline":
            return None
        raise ValidationError("malformed_input", f"missing {role} file: {path}")
    if path.suffix.lower() == ".csv":
        return load_csv_record(path, role)
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValidationError("malformed_input", f"invalid {role} JSON in {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise ValidationError("malformed_input", f"{role} JSON root must be an object")
    return data


def render_markdown_summary(report: dict[str, Any]) -> str:
    lines = [
        "# Agni Android Benchmark Comparison Report",
        "",
        f"- **Format**: `{report['format']}`",
        f"- **Overall Verdict**: **{report['overall_verdict'].upper()}**",
        f"- **Architecture / CPU Family**: `{report['architecture']}` / `{report['cpu_family']}`",
        f"- **Fixture SHA-256**: `{report['fixture_sha256']}`",
        f"- **Bootstrap**: {report['settings']['resamples']} resamples (seed `{report['settings']['seed']}`)",
        "",
        "| Benchmark | Budget | Gate | Verdict | Detail |",
        "|---|---|---|---|---|",
    ]
    for r in report["results"]:
        lines.append(
            f"| `{r['id']}` | `{r['budget_id']}` | {r['gate']} | **{r['verdict']}** | {r['reason']} |"
        )
    lines.append("")
    return "\n".join(lines)


def export_bundle(
    out_dir: Path,
    baseline: dict[str, Any] | None,
    candidate: dict[str, Any],
    report: dict[str, Any],
) -> dict[str, Path]:
    out = out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    paths: dict[str, Path] = {
        "candidate": out / "candidate.json",
        "samples": out / "samples.csv",
        "comparison": out / "comparison.json",
        "summary_md": out / "comparison.md",
    }
    if baseline is not None:
        paths["baseline"] = out / "baseline.json"
        paths["baseline"].write_text(json.dumps(baseline, indent=2) + "\n", encoding="utf-8")
    paths["candidate"].write_text(json.dumps(candidate, indent=2) + "\n", encoding="utf-8")

    csv_rows = report.get("_samples_rows", [])
    with paths["samples"].open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(
            fh,
            fieldnames=[
                "benchmark_id",
                "budget_id",
                "pair_index",
                "baseline_value",
                "candidate_value",
                "paired_ratio",
                "paired_delta",
                "unit",
            ],
        )
        writer.writeheader()
        writer.writerows(csv_rows)

    public_report = {k: v for k, v in report.items() if k != "_samples_rows"}
    paths["comparison"].write_text(json.dumps(public_report, indent=2) + "\n", encoding="utf-8")
    paths["summary_md"].write_text(render_markdown_summary(public_report), encoding="utf-8")
    return paths
