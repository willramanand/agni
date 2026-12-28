"""Sample schema validation, AB/BA scheduling, paired bootstrap CI, and summary regeneration."""

from __future__ import annotations

from collections import defaultdict
import math
import random
import statistics
from typing import Any, Iterable

from . import SCHEMA_SAMPLE, SCHEMA_SUMMARY

VALID_STATUSES: frozenset[str] = frozenset(
    {
        "measured",
        "unsupported",
        "unavailable",
        "timeout",
        "wrong-result",
        "harness-error",
        "incomplete",
        "not-run",
    }
)

VALID_ORACLES: frozenset[str] = frozenset({"pass", "fail", "pending", "skipped", "not-applicable"})

REQUIRED_SAMPLE_FIELDS: tuple[str, ...] = (
    "schema",
    "run",
    "trial",
    "pair",
    "arm",
    "order",
    "tool",
    "tool_revision",
    "case",
    "edit",
    "source_before",
    "source_after",
    "profile",
    "cache",
    "safety",
    "proof_mode",
    "measurement",
    "wall_ns",
    "cpu_ns",
    "peak_rss_bytes",
    "compiler_exit",
    "oracle",
    "status",
)


def nearest_rank_percentile(values: SequenceLike, p: float) -> float:
    vals = sorted(float(v) for v in values)
    if not vals:
        raise ValueError("percentile requires non-empty values")
    if not (0.0 < p <= 1.0):
        raise ValueError(f"percentile p must be in (0, 1], got {p}")
    idx = max(0, min(len(vals) - 1, math.ceil(p * len(vals)) - 1))
    return vals[idx]


SequenceLike = Iterable[int | float]


def geometric_mean(ratios: SequenceLike) -> float:
    vals = [float(v) for v in ratios]
    if not vals:
        raise ValueError("geometric_mean requires non-empty values")
    for v in vals:
        if not math.isfinite(v) or v <= 0.0:
            raise ValueError(f"geometric_mean requires positive finite ratios, got {v!r}")
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def time_reduction_pct(baseline: float, candidate: float) -> float:
    if baseline <= 0.0:
        raise ValueError("baseline must be > 0")
    return 100.0 * (1.0 - (candidate / baseline))


def speedup_ratio(baseline: float, candidate: float) -> float:
    if candidate <= 0.0:
        raise ValueError("candidate must be > 0")
    return baseline / candidate


def schedule_ab_pairs(num_pairs: int, seed: int) -> list[str]:
    rng = random.Random(seed)
    return [rng.choice(("AB", "BA")) for _ in range(num_pairs)]


def validate_sample(sample: dict[str, Any]) -> list[str]:
    errors: list[str] = []
    if not isinstance(sample, dict):
        return ["sample must be a JSON object"]
    for field in REQUIRED_SAMPLE_FIELDS:
        if field not in sample:
            errors.append(f"missing required field: {field}")
    if sample.get("schema") != SCHEMA_SAMPLE:
        errors.append(f"unexpected schema: {sample.get('schema')!r}")
    status = sample.get("status")
    if status not in VALID_STATUSES:
        errors.append(f"invalid status: {status!r}")
    oracle = sample.get("oracle")
    if oracle not in VALID_ORACLES:
        errors.append(f"invalid oracle: {oracle!r}")
    for id_field in ("run", "arm", "tool", "case", "edit", "profile", "cache", "safety", "proof_mode", "measurement"):
        val = sample.get(id_field)
        if not isinstance(val, str) or not val.strip():
            errors.append(f"concrete non-empty string required for {id_field}")
    if status == "measured":
        rev = sample.get("tool_revision")
        if not isinstance(rev, str) or not rev.strip() or rev in ("unknown", "from-run-manifest"):
            errors.append(f"measured sample requires concrete tool_revision, got {rev!r}")
        if oracle != "pass":
            errors.append(f"measured sample requires oracle=='pass', got {oracle!r}")
        wall = sample.get("wall_ns")
        if not isinstance(wall, (int, float)) or isinstance(wall, bool) or not math.isfinite(wall) or wall < 0:
            errors.append(f"measured sample requires non-negative finite wall_ns, got {wall!r}")
        for opt_num in ("cpu_ns", "peak_rss_bytes"):
            val = sample.get(opt_num)
            if val is not None and (
                not isinstance(val, (int, float)) or isinstance(val, bool) or not math.isfinite(val) or val < 0
            ):
                errors.append(f"{opt_num} must be null or non-negative finite number, got {val!r}")
        if not isinstance(sample.get("compiler_exit"), int) or isinstance(sample.get("compiler_exit"), bool):
            errors.append("measured sample requires integer compiler_exit")
    return errors


def paired_bootstrap_ci(
    ratios: list[float],
    *,
    resamples: int = 10_000,
    seed: int = 20261228,
    alpha: float = 0.05,
) -> tuple[float, float]:
    if not ratios:
        raise ValueError("paired_bootstrap_ci requires non-empty ratios")
    if len(ratios) == 1:
        return ratios[0], ratios[0]
    rng = random.Random(seed)
    n = len(ratios)
    medians: list[float] = []
    for _ in range(resamples):
        draw = [ratios[rng.randrange(n)] for _ in range(n)]
        medians.append(float(statistics.median(draw)))
    medians.sort()
    lo_idx = max(0, int(math.floor((alpha / 2.0) * resamples)))
    hi_idx = min(resamples - 1, int(math.ceil((1.0 - alpha / 2.0) * resamples)) - 1)
    return medians[lo_idx], medians[hi_idx]


def summarize_samples(
    samples: list[dict[str, Any]],
    *,
    bootstrap_resamples: int = 10_000,
    bootstrap_seed: int = 20261228,
) -> dict[str, Any]:
    """Deterministically regenerates numerical summary solely from raw sample dicts."""
    validation_errors: list[dict[str, Any]] = []
    status_counts: dict[str, int] = defaultdict(int)
    grouped: dict[tuple[str, str, str, str, str, str, str], list[dict[str, Any]]] = defaultdict(list)

    for idx, sample in enumerate(samples):
        errs = validate_sample(sample)
        if errs:
            validation_errors.append({"index": idx, "errors": errs})
            continue
        status_counts[sample["status"]] += 1
        key = (
            sample["tool"],
            sample["case"],
            sample["edit"],
            sample["profile"],
            sample["cache"],
            sample["safety"],
            sample["measurement"],
        )
        grouped[key].append(sample)

    groups_out: list[dict[str, Any]] = []
    for key in sorted(grouped):
        tool, case, edit, profile, cache, safety, measurement = key
        rows = grouped[key]
        by_arm: dict[str, list[dict[str, Any]]] = defaultdict(list)
        per_status: dict[str, int] = defaultdict(int)
        for r in rows:
            per_status[r["status"]] += 1
            if r["status"] == "measured":
                by_arm[r["arm"]].append(r)

        arm_stats: dict[str, dict[str, Any]] = {}
        for arm in sorted(by_arm):
            measured = by_arm[arm]
            walls_ms = [float(r["wall_ns"]) / 1_000_000.0 for r in measured]
            cpus_ms = [float(r["cpu_ns"]) / 1_000_000.0 for r in measured if r["cpu_ns"] is not None]
            rss_vals = [int(r["peak_rss_bytes"]) for r in measured if r["peak_rss_bytes"] is not None]
            revisions = sorted({r["tool_revision"] for r in measured})
            arm_stats[arm] = {
                "n": len(measured),
                "revisions": revisions,
                "wall_median_ms": float(statistics.median(walls_ms)),
                "wall_min_ms": min(walls_ms),
                "wall_max_ms": max(walls_ms),
                "wall_p95_ms": nearest_rank_percentile(walls_ms, 0.95),
                "wall_p99_ms": nearest_rank_percentile(walls_ms, 0.99),
                "cpu_n": len(cpus_ms),
                "cpu_median_ms": float(statistics.median(cpus_ms)) if cpus_ms else None,
                "peak_rss_max_bytes": max(rss_vals) if rss_vals else None,
            }

        paired_out: dict[str, Any] | None = None
        if "baseline" in by_arm and "candidate" in by_arm:
            sessions: dict[str, dict[int, dict[str, dict[str, Any]]]] = defaultdict(lambda: defaultdict(dict))
            for r in rows:
                sess = str(r.get("session", "s1"))
                sessions[sess][int(r["pair"])][r["arm"]] = r

            complete_wall_ratios: list[float] = []
            complete_cpu_ratios: list[float] = []
            abs_deltas_ms: list[float] = []
            incomplete_pairs = 0
            session_medians: dict[str, float] = {}

            for sess in sorted(sessions):
                sess_ratios: list[float] = []
                for pair_id in sorted(sessions[sess]):
                    pair_map = sessions[sess][pair_id]
                    b = pair_map.get("baseline")
                    c = pair_map.get("candidate")
                    if not b or not c or b["status"] != "measured" or c["status"] != "measured":
                        incomplete_pairs += 1
                        continue
                    b_w = float(b["wall_ns"])
                    c_w = float(c["wall_ns"])
                    if b_w <= 0.0:
                        incomplete_pairs += 1
                        continue
                    ratio = c_w / b_w
                    sess_ratios.append(ratio)
                    complete_wall_ratios.append(ratio)
                    abs_deltas_ms.append((c_w - b_w) / 1_000_000.0)
                    if b["cpu_ns"] is not None and c["cpu_ns"] is not None and float(b["cpu_ns"]) > 0.0:
                        complete_cpu_ratios.append(float(c["cpu_ns"]) / float(b["cpu_ns"]))
                if sess_ratios:
                    session_medians[sess] = float(statistics.median(sess_ratios))

            if complete_wall_ratios:
                med_ratio = float(statistics.median(complete_wall_ratios))
                ci_lo, ci_hi = paired_bootstrap_ci(
                    complete_wall_ratios,
                    resamples=bootstrap_resamples,
                    seed=bootstrap_seed,
                )
                cpu_med = float(statistics.median(complete_cpu_ratios)) if complete_cpu_ratios else None
                cpu_ci = (
                    list(
                        paired_bootstrap_ci(
                            complete_cpu_ratios,
                            resamples=bootstrap_resamples,
                            seed=bootstrap_seed + 1,
                        )
                    )
                    if complete_cpu_ratios
                    else None
                )
                sess_spread = (
                    (max(session_medians.values()) - min(session_medians.values()))
                    if len(session_medians) >= 2
                    else 0.0
                )
                paired_out = {
                    "complete_pairs": len(complete_wall_ratios),
                    "incomplete_pairs": incomplete_pairs,
                    "wall_ratio_median": med_ratio,
                    "wall_ratio_ci95": [ci_lo, ci_hi],
                    "wall_time_reduction_pct": time_reduction_pct(1.0, med_ratio),
                    "wall_speedup": speedup_ratio(1.0, med_ratio),
                    "wall_abs_delta_median_ms": float(statistics.median(abs_deltas_ms)),
                    "cpu_complete_pairs": len(complete_cpu_ratios),
                    "cpu_ratio_median": cpu_med,
                    "cpu_ratio_ci95": cpu_ci,
                    "session_medians": session_medians,
                    "session_disagreement": sess_spread,
                    "exploratory": len(complete_wall_ratios) < 10,
                }
            else:
                paired_out = {
                    "complete_pairs": 0,
                    "incomplete_pairs": incomplete_pairs,
                    "wall_ratio_median": None,
                }

        groups_out.append(
            {
                "tool": tool,
                "case": case,
                "edit": edit,
                "profile": profile,
                "cache": cache,
                "safety": safety,
                "measurement": measurement,
                "status_counts": dict(sorted(per_status.items())),
                "arms": arm_stats,
                "paired": paired_out,
            }
        )

    return {
        "schema": SCHEMA_SUMMARY,
        "total_samples": len(samples),
        "valid_samples": len(samples) - len(validation_errors),
        "validation_errors": validation_errors,
        "status_counts": dict(sorted(status_counts.items())),
        "groups": groups_out,
    }
