#!/usr/bin/env python3
"""Appendix B (`agni-performance-evidence/1`) validator, P00.4 stats, and guard evaluator.

CLI:
  python -I scripts/perf_evidence.py validate <file>
  python -I scripts/perf_evidence.py summarize <file> [--seed 1337] [--resamples 10000]
"""

from __future__ import annotations

import argparse
from decimal import Decimal
import json
import math
from pathlib import Path
import random
import sys
from typing import Any

SCHEMA = "agni-performance-evidence/1"

REQUIRED_TOP_LEVEL = (
    "schema",
    "phase",
    "experiment",
    "status",
    "baseline",
    "candidate",
    "host",
    "fixture",
    "configuration",
    "samples",
    "excluded_pairs",
    "verification",
    "summary",
    "evidence",
    "decision",
)

VALID_STATUSES = ("unrun", "ok", "failed", "inconclusive", "blocked")
ARMS = ("baseline", "candidate")
P95_QUALIFIED_MIN_SAMPLES = 60

_DURATION_KEYS = ("duration_ms", "wall_ms", "elapsed_ms")
_PAIR_DURATION_KEYS = {
    "baseline": ("baseline_ms", "baseline_wall_ms", "baseline_duration_ms"),
    "candidate": ("candidate_ms", "candidate_wall_ms", "candidate_duration_ms"),
}
_INPUT_KEYS = ("input_digest", "inputs_digest", "inputs", "source_digest")
_FLAG_KEYS = ("flags", "args", "compiler_flags")


def _is_nonempty_str(value: Any) -> bool:
    return isinstance(value, str) and bool(value.strip())


def _is_valid_pair_id(value: Any) -> bool:
    if isinstance(value, bool) or value is None:
        return False
    if isinstance(value, int):
        return True
    if isinstance(value, str):
        return bool(value.strip())
    return False


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(float(value))


def _to_decimal(value: float | int | str) -> Decimal:
    return Decimal(str(value))


def _median_sorted(sorted_vals: list[float]) -> float:
    n = len(sorted_vals)
    mid = n // 2
    if n % 2 == 1:
        return float(sorted_vals[mid])
    return 0.5 * (float(sorted_vals[mid - 1]) + float(sorted_vals[mid]))


def _median(values: list[float]) -> float:
    if not values:
        raise ValueError("Cannot compute median of empty sequence")
    return _median_sorted(sorted(values))


def _percentile_linear(sorted_vals: list[float], pct: float) -> float:
    n = len(sorted_vals)
    if n == 0:
        raise ValueError("Cannot compute percentile of empty sequence")
    if n == 1:
        return float(sorted_vals[0])
    pos = (pct / 100.0) * (n - 1)
    lo = math.floor(pos)
    hi = math.ceil(pos)
    frac = pos - lo
    return float(sorted_vals[lo] + frac * (sorted_vals[hi] - sorted_vals[lo]))


def _nearest_rank_p95(sorted_vals: list[float]) -> float:
    n = len(sorted_vals)
    if n == 0:
        raise ValueError("Cannot compute p95 of empty sequence")
    # Integer ceiling of 0.95 * n avoids floating-point rounding drift at n=20, 60, 100.
    rank = (95 * n + 99) // 100
    idx = max(0, min(n - 1, rank - 1))
    return float(sorted_vals[idx])


def _extract_key(mapping: dict[str, Any], keys: tuple[str, ...]) -> tuple[bool, Any]:
    for key in keys:
        if key in mapping:
            return True, mapping[key]
    return False, None


def _extract_arm_duration(arm_obj: Any, fallback_container: dict[str, Any], arm: str) -> tuple[bool, Any]:
    if isinstance(arm_obj, dict):
        found, val = _extract_key(arm_obj, _DURATION_KEYS)
        if found:
            return True, val
    return _extract_key(fallback_container, _PAIR_DURATION_KEYS[arm])


def _canonical_value(value: Any) -> Any:
    if isinstance(value, list):
        return tuple(_canonical_value(item) for item in value)
    if isinstance(value, dict):
        return tuple(sorted((k, _canonical_value(v)) for k, v in value.items()))
    return value


def _check_arm_consistency(
    pair_id: Any,
    base_meta: dict[str, Any],
    cand_meta: dict[str, Any],
    pair_meta: dict[str, Any],
    errors: list[str],
) -> None:
    p_in_found, p_in = _extract_key(pair_meta, _INPUT_KEYS)
    b_in_found, b_in = _extract_key(base_meta, _INPUT_KEYS)
    c_in_found, c_in = _extract_key(cand_meta, _INPUT_KEYS)
    if b_in_found or c_in_found:
        if not (b_in_found and c_in_found):
            errors.append(f"pair {pair_id}: input specification missing on one arm")
        elif _canonical_value(b_in) != _canonical_value(c_in):
            errors.append(f"pair {pair_id}: mismatched inputs between baseline and candidate")
        if p_in_found and b_in_found and _canonical_value(p_in) != _canonical_value(b_in):
            errors.append(f"pair {pair_id}: baseline input does not match pair input")
        if p_in_found and c_in_found and _canonical_value(p_in) != _canonical_value(c_in):
            errors.append(f"pair {pair_id}: candidate input does not match pair input")

    p_fl_found, p_fl = _extract_key(pair_meta, _FLAG_KEYS)
    b_fl_found, b_fl = _extract_key(base_meta, _FLAG_KEYS)
    c_fl_found, c_fl = _extract_key(cand_meta, _FLAG_KEYS)
    if b_fl_found or c_fl_found:
        if not (b_fl_found and c_fl_found):
            errors.append(f"pair {pair_id}: flags missing on one arm")
        elif _canonical_value(b_fl) != _canonical_value(c_fl):
            errors.append(f"pair {pair_id}: mismatched flags between baseline and candidate")
        if p_fl_found and b_fl_found and _canonical_value(p_fl) != _canonical_value(b_fl):
            errors.append(f"pair {pair_id}: baseline flags do not match pair flags")
        if p_fl_found and c_fl_found and _canonical_value(p_fl) != _canonical_value(c_fl):
            errors.append(f"pair {pair_id}: candidate flags do not match pair flags")


def _extract_cluster(pair_meta: dict[str, Any], base_meta: dict[str, Any], cand_meta: dict[str, Any]) -> str | None:
    for src in (pair_meta, base_meta, cand_meta):
        for key in ("cluster_id", "shared_server_session", "server_session"):
            val = src.get(key)
            if val is not None and not isinstance(val, bool):
                text = str(val).strip()
                if text:
                    return text
    return None


def _extract_stratum_field(
    pair_meta: dict[str, Any],
    base_meta: dict[str, Any],
    cand_meta: dict[str, Any],
    key: str,
) -> str:
    for src in (pair_meta, base_meta, cand_meta):
        val = src.get(key)
        if val is not None and not isinstance(val, bool):
            text = str(val).strip()
            if text:
                return text
    return "default"


def _parse_pairs(
    samples: Any,
    excluded_ids: set[Any] | None = None,
) -> tuple[list[dict[str, Any]], list[str]]:
    """Parse pair-form or long-form arm rows into normalized pairs + validation errors."""
    errors: list[str] = []
    if not isinstance(samples, list):
        return [], ["samples must be a list"]

    excluded = excluded_ids or set()
    # Map pair_id -> {"pair_meta": dict, "arms": {"baseline": dict, "candidate": dict}, "durations": {...}}
    by_id: dict[Any, dict[str, Any]] = {}
    seen_pair_rows: set[Any] = set()
    seen_arm_rows: set[tuple[Any, str]] = set()
    order_ids: list[Any] = []

    for idx, entry in enumerate(samples):
        if not isinstance(entry, dict):
            errors.append(f"samples[{idx}] must be an object")
            continue
        pair_id = entry.get("pair_id")
        if not _is_valid_pair_id(pair_id):
            errors.append(f"samples[{idx}]: missing or invalid pair_id")
            continue
        if pair_id in excluded:
            continue

        if "arm" in entry:
            arm = entry.get("arm")
            if arm not in ARMS:
                errors.append(f"samples[{idx}] (pair {pair_id}): invalid arm {arm!r}")
                continue
            if (pair_id, arm) in seen_arm_rows:
                errors.append(f"samples[{idx}] (pair {pair_id}): duplicate arm {arm!r}")
                continue
            if pair_id in seen_pair_rows:
                errors.append(f"samples[{idx}] (pair {pair_id}): mixed pair-form and arm-form rows")
                continue
            seen_arm_rows.add((pair_id, arm))
            record = by_id.get(pair_id)
            if record is None:
                record = {"pair_id": pair_id, "pair_meta": {}, "arms": {}, "durations": {}}
                by_id[pair_id] = record
                order_ids.append(pair_id)
            record["arms"][arm] = entry
            dur_found, dur_val = _extract_key(entry, _DURATION_KEYS)
            if dur_found:
                record["durations"][arm] = dur_val
        else:
            if pair_id in seen_pair_rows or pair_id in by_id:
                errors.append(f"samples[{idx}] (pair {pair_id}): duplicate pair_id")
                continue
            seen_pair_rows.add(pair_id)
            record = {"pair_id": pair_id, "pair_meta": entry, "arms": {}, "durations": {}}
            by_id[pair_id] = record
            order_ids.append(pair_id)

            for arm in ARMS:
                arm_val = entry.get(arm)
                has_arm_obj = isinstance(arm_val, dict)
                dur_found, dur_val = _extract_arm_duration(arm_val, entry, arm)
                if has_arm_obj or dur_found:
                    record["arms"][arm] = arm_val if has_arm_obj else {}
                    if dur_found:
                        record["durations"][arm] = dur_val
                elif arm in entry and arm_val is not None:
                    errors.append(f"samples[{idx}] (pair {pair_id}): {arm} must be an object")

    valid_pairs: list[dict[str, Any]] = []
    for pair_id in order_ids:
        record = by_id[pair_id]
        arms = record["arms"]
        durations = record["durations"]
        pair_ok = True

        for arm in ARMS:
            if arm not in arms:
                errors.append(f"pair {pair_id}: missing {arm} arm")
                pair_ok = False
                continue
            if arm not in durations:
                errors.append(f"pair {pair_id}: missing {arm} duration")
                pair_ok = False
                continue
            dur = durations[arm]
            if dur is None:
                errors.append(f"pair {pair_id}: null {arm} duration")
                pair_ok = False
            elif not _is_number(dur):
                errors.append(f"pair {pair_id}: non-numeric or non-finite {arm} duration {dur!r}")
                pair_ok = False
            elif float(dur) <= 0.0:
                errors.append(f"pair {pair_id}: non-positive {arm} duration {dur!r}")
                pair_ok = False

        base_meta = arms.get("baseline", {})
        cand_meta = arms.get("candidate", {})
        pair_meta = record["pair_meta"]
        if "baseline" in arms and "candidate" in arms:
            before = len(errors)
            _check_arm_consistency(pair_id, base_meta, cand_meta, pair_meta, errors)
            if len(errors) != before:
                pair_ok = False

        # Validate optional cpu_ms if provided.
        for arm, meta in (("baseline", base_meta), ("candidate", cand_meta)):
            if "cpu_ms" in meta and meta["cpu_ms"] is not None:
                if not _is_number(meta["cpu_ms"]) or float(meta["cpu_ms"]) < 0.0:
                    errors.append(f"pair {pair_id}: invalid {arm} cpu_ms {meta['cpu_ms']!r}")
                    pair_ok = False

        if pair_ok:
            valid_pairs.append({
                "pair_id": pair_id,
                "baseline_ms": float(durations["baseline"]),
                "candidate_ms": float(durations["candidate"]),
                "session": _extract_stratum_field(pair_meta, base_meta, cand_meta, "session"),
                "order": _extract_stratum_field(pair_meta, base_meta, cand_meta, "order"),
                "cluster_id": _extract_cluster(pair_meta, base_meta, cand_meta),
            })

    return valid_pairs, errors


def _validate_excluded_pairs(excluded_pairs: Any) -> tuple[set[Any], list[str]]:
    errors: list[str] = []
    excluded_ids: set[Any] = set()
    if not isinstance(excluded_pairs, list):
        return excluded_ids, ["excluded_pairs must be a list"]

    for idx, entry in enumerate(excluded_pairs):
        if not isinstance(entry, dict):
            errors.append(f"excluded_pairs[{idx}] must be an object")
            continue
        pair_id = entry.get("pair_id")
        if not _is_valid_pair_id(pair_id):
            errors.append(f"excluded_pairs[{idx}]: missing or invalid pair_id")
            continue
        if pair_id in excluded_ids:
            errors.append(f"excluded_pairs[{idx}]: duplicate pair_id {pair_id!r}")
            continue
        reason = entry.get("reason")
        if not _is_nonempty_str(reason):
            errors.append(f"excluded_pairs[{idx}] (pair {pair_id}): missing explicit exclusion reason")
            continue
        excluded_ids.add(pair_id)

    return excluded_ids, errors


def validate_evidence(doc: Any) -> list[str]:
    """Validate an `agni-performance-evidence/1` document and return error strings."""
    if not isinstance(doc, dict):
        return ["document must be a JSON object"]

    errors: list[str] = []
    for key in REQUIRED_TOP_LEVEL:
        if key not in doc:
            errors.append(f"missing required field: {key}")

    if "schema" in doc and doc["schema"] != SCHEMA:
        errors.append(f"invalid schema: expected {SCHEMA!r}, got {doc['schema']!r}")

    if "phase" in doc and not _is_nonempty_str(doc["phase"]):
        errors.append("phase must be a non-empty string")

    if "experiment" in doc and not _is_nonempty_str(doc["experiment"]):
        errors.append("experiment must be a non-empty string")

    status = doc.get("status")
    if "status" in doc and status not in VALID_STATUSES:
        errors.append(f"invalid status: expected one of {VALID_STATUSES}, got {status!r}")

    for obj_key in ("baseline", "candidate", "host", "fixture", "configuration", "verification", "summary", "decision"):
        if obj_key in doc and not isinstance(doc[obj_key], dict):
            errors.append(f"{obj_key} must be an object")

    if "evidence" in doc and not isinstance(doc["evidence"], (dict, list)):
        errors.append("evidence must be an object or list")

    excluded_ids: set[Any] = set()
    if "excluded_pairs" in doc:
        excluded_ids, excl_errors = _validate_excluded_pairs(doc["excluded_pairs"])
        errors.extend(excl_errors)

    valid_pairs: list[dict[str, Any]] = []
    if "samples" in doc:
        valid_pairs, sample_errors = _parse_pairs(doc["samples"], excluded_ids=excluded_ids)
        errors.extend(sample_errors)

    if status == "ok":
        for arm in ("baseline", "candidate"):
            arm_obj = doc.get(arm)
            if isinstance(arm_obj, dict):
                if not _is_nonempty_str(arm_obj.get("commit")):
                    errors.append(f"status 'ok' requires non-empty {arm}.commit")
                if not _is_nonempty_str(arm_obj.get("binary_digest")):
                    errors.append(f"status 'ok' requires non-empty {arm}.binary_digest")

        host = doc.get("host")
        if isinstance(host, dict):
            if not _is_nonempty_str(host.get("os")):
                errors.append("status 'ok' requires non-empty host.os")
            if not _is_nonempty_str(host.get("cpu")):
                errors.append("status 'ok' requires non-empty host.cpu")

        fixture = doc.get("fixture")
        if isinstance(fixture, dict):
            if not _is_nonempty_str(fixture.get("input_digest")):
                errors.append("status 'ok' requires non-empty fixture.input_digest")

        verification = doc.get("verification")
        if isinstance(verification, dict):
            clean_ref = verification.get("clean_reference")
            if (
                clean_ref is None
                or clean_ref is False
                or (isinstance(clean_ref, str) and not clean_ref.strip())
                or (isinstance(clean_ref, (dict, list)) and not clean_ref)
            ):
                errors.append("status 'ok' requires valid verification.clean_reference")

        samples = doc.get("samples")
        if isinstance(samples, list) and len(samples) == 0:
            errors.append("status 'ok' requires non-empty samples")
        elif isinstance(samples, list) and not valid_pairs:
            errors.append("status 'ok' requires at least one valid complete pair")

    return errors


def geometric_mean(ratios: list[float] | tuple[float, ...]) -> float:
    """Compute exact-list geometric mean of strictly positive finite ratios."""
    if not isinstance(ratios, (list, tuple)) or len(ratios) == 0:
        raise ValueError("geometric_mean requires a non-empty list or tuple of positive numbers")
    logs: list[float] = []
    for idx, value in enumerate(ratios):
        if value is None:
            raise ValueError(f"geometric_mean entry [{idx}] is missing (None)")
        if not _is_number(value):
            raise ValueError(f"geometric_mean entry [{idx}] is not a finite number: {value!r}")
        fval = float(value)
        if fval <= 0.0:
            raise ValueError(f"geometric_mean entry [{idx}] must be > 0, got {fval!r}")
        logs.append(math.log(fval))
    return math.exp(math.fsum(logs) / len(logs))


def _summarize_arm_series(values: list[float]) -> dict[str, Any]:
    s = sorted(values)
    n = len(s)
    q1 = _percentile_linear(s, 25.0)
    q3 = _percentile_linear(s, 75.0)
    p95_qualified = n >= P95_QUALIFIED_MIN_SAMPLES
    return {
        "n": n,
        "median_ms": _median_sorted(s),
        "q1_ms": q1,
        "q3_ms": q3,
        "iqr_ms": q3 - q1,
        "min_ms": float(s[0]),
        "max_ms": float(s[-1]),
        "range_ms": [float(s[0]), float(s[-1])],
        "p95_ms": _nearest_rank_p95(s),
        "p95_qualified": p95_qualified,
        "p95_status": "qualified" if p95_qualified else "exploratory",
    }


def _build_strata_clusters(pairs: list[dict[str, Any]]) -> tuple[dict[tuple[str, str], list[tuple[float, ...]]], dict[str, Any]]:
    """Group pairs into strata keyed by (session, order), preserving clusters intact."""
    # First detect explicit clusters so a cluster spanning multiple orders is never split.
    explicit_clusters: dict[str, list[dict[str, Any]]] = {}
    singletons: list[dict[str, Any]] = []
    for pair in pairs:
        cid = pair["cluster_id"]
        if cid is not None:
            explicit_clusters.setdefault(cid, []).append(pair)
        else:
            singletons.append(pair)

    strata: dict[tuple[str, str], list[tuple[float, ...]]] = {}

    for cid in sorted(explicit_clusters):
        members = explicit_clusters[cid]
        sessions = sorted({m["session"] for m in members})
        orders = sorted({m["order"] for m in members})
        session_key = sessions[0] if len(sessions) == 1 else "|".join(sessions)
        order_key = orders[0] if len(orders) == 1 else "|".join(orders)
        skey = (session_key, order_key)
        cluster_ratios = tuple(m["candidate_ms"] / m["baseline_ms"] for m in members)
        strata.setdefault(skey, []).append(cluster_ratios)

    for pair in singletons:
        skey = (pair["session"], pair["order"])
        strata.setdefault(skey, []).append((pair["candidate_ms"] / pair["baseline_ms"],))

    ordered_strata = {k: strata[k] for k in sorted(strata)}
    meta = {
        "strata_count": len(ordered_strata),
        "cluster_count": sum(len(units) for units in ordered_strata.values()),
        "has_explicit_clusters": bool(explicit_clusters),
        "strata": [
            {
                "session": k[0],
                "order": k[1],
                "units": len(units),
                "pairs": sum(len(u) for u in units),
            }
            for k, units in ordered_strata.items()
        ],
    }
    return ordered_strata, meta


def _stratified_bootstrap_ci(
    strata: dict[tuple[str, str], list[tuple[float, ...]]],
    seed: int,
    resamples: int,
) -> list[float]:
    if isinstance(resamples, bool) or not isinstance(resamples, int) or resamples < 1:
        raise ValueError(f"resamples must be a positive integer, got {resamples!r}")
    rng = random.Random(seed)
    strata_units = [units for _, units in sorted(strata.items())]
    all_singleton = all(len(u) == 1 for units in strata_units for u in units)

    boot_medians: list[float] = []
    if all_singleton:
        flat_strata = [[u[0] for u in units] for units in strata_units]
        total_n = sum(len(s) for s in flat_strata)
        mid = total_n // 2
        is_odd = total_n % 2 == 1
        choices = rng.choices
        for _ in range(resamples):
            drawn: list[float] = []
            for s in flat_strata:
                drawn.extend(choices(s, k=len(s)))
            drawn.sort()
            boot_medians.append(drawn[mid] if is_odd else 0.5 * (drawn[mid - 1] + drawn[mid]))
    else:
        choices = rng.choices
        for _ in range(resamples):
            drawn = []
            for units in strata_units:
                for cluster in choices(units, k=len(units)):
                    drawn.extend(cluster)
            drawn.sort()
            boot_medians.append(_median_sorted(drawn))

    boot_medians.sort()
    return [
        _percentile_linear(boot_medians, 2.5),
        _percentile_linear(boot_medians, 97.5),
    ]


def summarize_pairs(
    samples: list[dict[str, Any]],
    seed: int = 1337,
    resamples: int = 10000,
    excluded_pairs: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """Compute P00.4 paired summary statistics and stratified cluster bootstrap CI."""
    excluded_ids: set[Any] = set()
    if excluded_pairs is not None:
        excluded_ids, excl_errors = _validate_excluded_pairs(excluded_pairs)
        if excl_errors:
            raise ValueError("; ".join(excl_errors))

    pairs, parse_errors = _parse_pairs(samples, excluded_ids=excluded_ids)
    if parse_errors:
        raise ValueError("; ".join(parse_errors))
    if not pairs:
        raise ValueError("Cannot summarize empty valid pair list")

    base_vals = [p["baseline_ms"] for p in pairs]
    cand_vals = [p["candidate_ms"] for p in pairs]
    ratios = [p["candidate_ms"] / p["baseline_ms"] for p in pairs]
    diffs = [p["candidate_ms"] - p["baseline_ms"] for p in pairs]

    median_ratio = _median(ratios)
    reduction_pct = 100.0 * (1.0 - median_ratio)
    median_abs_diff_ms = _median(diffs)

    base_summary = _summarize_arm_series(base_vals)
    cand_summary = _summarize_arm_series(cand_vals)
    sorted_ratios = sorted(ratios)
    p95_qualified = len(pairs) >= P95_QUALIFIED_MIN_SAMPLES

    strata, strata_meta = _build_strata_clusters(pairs)
    ci_95 = _stratified_bootstrap_ci(strata, seed=seed, resamples=resamples)

    result: dict[str, Any] = {
        "n_pairs": len(pairs),
        "excluded_count": len(excluded_ids),
        "seed": seed,
        "resamples": resamples,
        "pair_ratios": ratios,
        "median_ratio": median_ratio,
        "reduction_pct": reduction_pct,
        "median_abs_diff_ms": median_abs_diff_ms,
        "median_delta_ms": cand_summary["median_ms"] - base_summary["median_ms"],
        "baseline": base_summary,
        "candidate": cand_summary,
        "p95_qualified": p95_qualified,
        "p95_status": "qualified" if p95_qualified else "exploratory",
        "baseline_p95_ms": base_summary["p95_ms"],
        "candidate_p95_ms": cand_summary["p95_ms"],
        "ratio_p95": _nearest_rank_p95(sorted_ratios),
        "bootstrap_ci_95": ci_95,
        "stratification": strata_meta,
    }
    if not p95_qualified:
        result["exploratory_range_ms"] = {
            "baseline": base_summary["range_ms"],
            "candidate": cand_summary["range_ms"],
            "ratio": [float(sorted_ratios[0]), float(sorted_ratios[-1])],
        }
    return result


def _resolve_ratio(
    spec: dict[str, Any],
    ratio_key: str,
    base_key: str,
    cand_key: str,
    pct_key: str | None = None,
) -> Decimal | None:
    if ratio_key in spec and spec[ratio_key] is not None:
        return _to_decimal(spec[ratio_key])
    if base_key in spec and cand_key in spec and spec[base_key] is not None and spec[cand_key] is not None:
        base = _to_decimal(spec[base_key])
        cand = _to_decimal(spec[cand_key])
        if base <= 0:
            raise ValueError(f"{base_key} must be > 0, got {spec[base_key]!r}")
        return cand / base
    if pct_key and pct_key in spec and spec[pct_key] is not None:
        return Decimal("1") + (_to_decimal(spec[pct_key]) / Decimal("100"))
    return None


def _eval_wall_guard(wall: dict[str, Any] | None) -> tuple[dict[str, Any], list[str]]:
    if not wall:
        return {"evaluated": False, "passed": True, "violations": [], "details": {}}, []

    violations: list[str] = []
    details: dict[str, Any] = {}

    median_ratio: Decimal | None = None
    if "median_ratio" in wall and wall["median_ratio"] is not None:
        median_ratio = _to_decimal(wall["median_ratio"])
    elif (
        "baseline_median_ms" in wall
        and "candidate_median_ms" in wall
        and wall["baseline_median_ms"] is not None
        and wall["candidate_median_ms"] is not None
    ):
        bmed = _to_decimal(wall["baseline_median_ms"])
        cmed = _to_decimal(wall["candidate_median_ms"])
        if bmed <= 0:
            raise ValueError("wall baseline_median_ms must be > 0")
        median_ratio = cmed / bmed
    elif isinstance(wall.get("baseline"), dict) and isinstance(wall.get("candidate"), dict):
        bmed = _to_decimal(wall["baseline"]["median_ms"])
        cmed = _to_decimal(wall["candidate"]["median_ms"])
        median_ratio = cmed / bmed

    median_delta_ms: Decimal | None = None
    for key in ("median_delta_ms", "median_abs_diff_ms"):
        if key in wall and wall[key] is not None:
            median_delta_ms = _to_decimal(wall[key])
            break
    if (
        median_delta_ms is None
        and "baseline_median_ms" in wall
        and "candidate_median_ms" in wall
        and wall["baseline_median_ms"] is not None
        and wall["candidate_median_ms"] is not None
    ):
        median_delta_ms = _to_decimal(wall["candidate_median_ms"]) - _to_decimal(wall["baseline_median_ms"])
    elif (
        median_delta_ms is None
        and isinstance(wall.get("baseline"), dict)
        and isinstance(wall.get("candidate"), dict)
        and "median_ms" in wall["baseline"]
        and "median_ms" in wall["candidate"]
    ):
        median_delta_ms = _to_decimal(wall["candidate"]["median_ms"]) - _to_decimal(wall["baseline"]["median_ms"])

    if median_ratio is not None and median_delta_ms is not None:
        details["median_ratio"] = float(median_ratio)
        details["median_delta_ms"] = float(median_delta_ms)
        if median_ratio > Decimal("1.05") and median_delta_ms > Decimal("2.0"):
            violations.append(
                f"wall median regression: ratio={float(median_ratio):.6f} (>1.05) and delta={float(median_delta_ms):.3f}ms (>2ms)"
            )

    p95_qualified = bool(wall.get("p95_qualified", False))
    details["p95_qualified"] = p95_qualified
    if p95_qualified:
        b95 = wall.get("baseline_p95_ms")
        c95 = wall.get("candidate_p95_ms")
        if b95 is None and isinstance(wall.get("baseline"), dict):
            b95 = wall["baseline"].get("p95_ms")
        if c95 is None and isinstance(wall.get("candidate"), dict):
            c95 = wall["candidate"].get("p95_ms")
        p95_ratio: Decimal | None = None
        p95_delta: Decimal | None = None
        if b95 is not None and c95 is not None:
            b95_d = _to_decimal(b95)
            c95_d = _to_decimal(c95)
            if b95_d <= 0:
                raise ValueError("wall baseline_p95_ms must be > 0")
            p95_ratio = c95_d / b95_d
            p95_delta = c95_d - b95_d
        else:
            if wall.get("p95_ratio") is not None:
                p95_ratio = _to_decimal(wall["p95_ratio"])
            if wall.get("p95_delta_ms") is not None:
                p95_delta = _to_decimal(wall["p95_delta_ms"])
        if p95_ratio is not None and p95_delta is not None:
            details["p95_ratio"] = float(p95_ratio)
            details["p95_delta_ms"] = float(p95_delta)
            if p95_ratio > Decimal("1.10") and p95_delta > Decimal("5.0"):
                violations.append(
                    f"wall p95 regression: ratio={float(p95_ratio):.6f} (>1.10) and delta={float(p95_delta):.3f}ms (>5ms)"
                )

    return {
        "evaluated": True,
        "passed": not violations,
        "violations": violations,
        "details": details,
    }, violations


def _eval_cpu_guard(cpu: dict[str, Any] | None) -> tuple[dict[str, Any], list[str]]:
    if not cpu:
        return {"evaluated": False, "passed": True, "violations": [], "details": {}}, []

    violations: list[str] = []
    ratio = _resolve_ratio(cpu, "ratio", "baseline_median_ms", "candidate_median_ms")
    if ratio is None and cpu.get("median_ratio") is not None:
        ratio = _to_decimal(cpu["median_ratio"])
    if ratio is None and isinstance(cpu.get("baseline"), dict) and isinstance(cpu.get("candidate"), dict):
        bmed = _to_decimal(cpu["baseline"]["median_ms"])
        cmed = _to_decimal(cpu["candidate"]["median_ms"])
        ratio = cmed / bmed

    delta: Decimal | None = None
    for key in ("median_delta_ms", "median_abs_diff_ms", "delta_ms"):
        if key in cpu and cpu[key] is not None:
            delta = _to_decimal(cpu[key])
            break
    if (
        delta is None
        and "baseline_median_ms" in cpu
        and "candidate_median_ms" in cpu
        and cpu["baseline_median_ms"] is not None
        and cpu["candidate_median_ms"] is not None
    ):
        delta = _to_decimal(cpu["candidate_median_ms"]) - _to_decimal(cpu["baseline_median_ms"])
    elif (
        delta is None
        and isinstance(cpu.get("baseline"), dict)
        and isinstance(cpu.get("candidate"), dict)
        and "median_ms" in cpu["baseline"]
        and "median_ms" in cpu["candidate"]
    ):
        delta = _to_decimal(cpu["candidate"]["median_ms"]) - _to_decimal(cpu["baseline"]["median_ms"])

    details: dict[str, Any] = {}
    if ratio is not None:
        details["ratio"] = float(ratio)
    if delta is not None:
        details["median_delta_ms"] = float(delta)

    if ratio is not None and delta is not None:
        if ratio > Decimal("1.05") and delta >= Decimal("5.0"):
            violations.append(
                f"cpu gate regression: ratio={float(ratio):.6f} (>1.05) and median_delta={float(delta):.3f}ms (>=5ms)"
            )

    return {
        "evaluated": True,
        "passed": not violations,
        "violations": violations,
        "details": details,
    }, violations


def _eval_codegen_guard(codegen: dict[str, Any] | None) -> tuple[dict[str, Any], list[str]]:
    if not codegen:
        return {"evaluated": False, "passed": True, "violations": [], "details": {}}, []

    violations: list[str] = []
    details: dict[str, Any] = {}

    case_ratios_raw = codegen.get("case_ratios")
    if case_ratios_raw is not None:
        if isinstance(case_ratios_raw, dict):
            items = list(case_ratios_raw.items())
        elif isinstance(case_ratios_raw, (list, tuple)):
            items = [(f"case[{i}]", val) for i, val in enumerate(case_ratios_raw)]
        else:
            raise ValueError("codegen.case_ratios must be a list or dict")

        float_vals: list[float] = []
        for name, val in items:
            dval = _to_decimal(val)
            float_vals.append(float(val))
            if dval > Decimal("1.03"):
                violations.append(f"codegen case regression ({name}): ratio={float(dval):.6f} (>1.03)")

        if float_vals:
            gm = geometric_mean(float_vals)
            details["geomean_ratio"] = gm
            if _to_decimal(gm) > Decimal("1.01"):
                violations.append(f"codegen geomean regression: ratio={gm:.6f} (>1.01)")
    elif codegen.get("geomean_ratio") is not None:
        gm_d = _to_decimal(codegen["geomean_ratio"])
        details["geomean_ratio"] = float(gm_d)
        if gm_d > Decimal("1.01"):
            violations.append(f"codegen geomean regression: ratio={float(gm_d):.6f} (>1.01)")

    text_ratio = _resolve_ratio(
        codegen, "text_ratio", "baseline_text_bytes", "candidate_text_bytes", "text_growth_pct"
    )
    if text_ratio is not None:
        details["text_ratio"] = float(text_ratio)
        if text_ratio > Decimal("1.03"):
            violations.append(f"codegen text growth regression: ratio={float(text_ratio):.6f} (>1.03)")

    total_ratio = _resolve_ratio(
        codegen,
        "total_artifact_ratio",
        "baseline_total_bytes",
        "candidate_total_bytes",
        "total_artifact_growth_pct",
    )
    if total_ratio is not None:
        details["total_artifact_ratio"] = float(total_ratio)
        if total_ratio > Decimal("1.05"):
            violations.append(f"codegen total artifact growth regression: ratio={float(total_ratio):.6f} (>1.05)")

    return {
        "evaluated": True,
        "passed": not violations,
        "violations": violations,
        "details": details,
    }, violations


def _eval_memory_guard(memory: dict[str, Any] | None) -> tuple[dict[str, Any], list[str]]:
    if not memory:
        return {"evaluated": False, "passed": True, "violations": [], "details": {}}, []

    violations: list[str] = []
    details: dict[str, Any] = {}

    peak_ratio = _resolve_ratio(
        memory,
        "peak_active_ratio",
        "baseline_peak_active_bytes",
        "candidate_peak_active_bytes",
        "peak_active_growth_pct",
    )
    if peak_ratio is not None:
        details["peak_active_ratio"] = float(peak_ratio)
        if peak_ratio > Decimal("1.10"):
            violations.append(f"memory peak active regression: ratio={float(peak_ratio):.6f} (>1.10)")

    steady_ratio = _resolve_ratio(
        memory,
        "steady_retained_ratio",
        "baseline_steady_retained_bytes",
        "candidate_steady_retained_bytes",
        "steady_retained_growth_pct",
    )
    if steady_ratio is not None:
        details["steady_retained_ratio"] = float(steady_ratio)
        within_budget = False
        if memory.get("steady_retained_budget_bytes") is not None and memory.get("candidate_steady_retained_bytes") is not None:
            within_budget = (
                _to_decimal(memory["candidate_steady_retained_bytes"])
                <= _to_decimal(memory["steady_retained_budget_bytes"])
            )
        elif "steady_retained_within_budget" in memory and memory["steady_retained_within_budget"] is not None:
            within_budget = bool(memory["steady_retained_within_budget"])
        details["steady_retained_within_budget"] = within_budget
        if steady_ratio > Decimal("1.05") and not within_budget:
            violations.append(
                f"memory steady retained regression outside budget: ratio={float(steady_ratio):.6f} (>1.05)"
            )

    return {
        "evaluated": True,
        "passed": not violations,
        "violations": violations,
        "details": details,
    }, violations


def evaluate_guards(
    wall: dict[str, Any] | None = None,
    cpu: dict[str, Any] | None = None,
    codegen: dict[str, Any] | None = None,
    memory: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Evaluate Common Decision Rules across wall, CPU, generated code, and memory guards."""
    wall_res, wall_v = _eval_wall_guard(wall)
    cpu_res, cpu_v = _eval_cpu_guard(cpu)
    codegen_res, codegen_v = _eval_codegen_guard(codegen)
    memory_res, memory_v = _eval_memory_guard(memory)
    regressions = [*wall_v, *cpu_v, *codegen_v, *memory_v]
    return {
        "passed": not regressions,
        "regressions": regressions,
        "guards": {
            "wall": wall_res,
            "cpu": cpu_res,
            "codegen": codegen_res,
            "memory": memory_res,
        },
    }


def _load_json(path_str: str) -> Any:
    path = Path(path_str)
    with path.open("r", encoding="utf-8") as fh:
        return json.load(fh)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate or summarize agni-performance-evidence/1 JSON.")
    sub = parser.add_subparsers(dest="command", required=True)

    p_val = sub.add_parser("validate", help="Validate evidence JSON schema and sample rules.")
    p_val.add_argument("file", help="Path to evidence JSON file.")

    p_sum = sub.add_parser("summarize", help="Summarize paired samples with stratified bootstrap.")
    p_sum.add_argument("file", help="Path to evidence JSON file.")
    p_sum.add_argument("--seed", type=int, default=1337, help="Bootstrap RNG seed (default: 1337).")
    p_sum.add_argument("--resamples", type=int, default=10000, help="Bootstrap resamples (default: 10000).")

    args = parser.parse_args(argv)

    try:
        doc = _load_json(args.file)
    except (OSError, json.JSONDecodeError) as exc:
        print(f"error: failed to read {args.file}: {exc}", file=sys.stderr)
        return 2

    if args.command == "validate":
        errors = validate_evidence(doc)
        print(json.dumps({"valid": not errors, "errors": errors}, indent=2))
        return 0 if not errors else 1

    if not isinstance(doc, dict) or "samples" not in doc:
        print(json.dumps({"error": "document must be an object with 'samples'"}, indent=2))
        return 1

    try:
        summary = summarize_pairs(
            doc["samples"],
            seed=args.seed,
            resamples=args.resamples,
            excluded_pairs=doc.get("excluded_pairs"),
        )
    except ValueError as exc:
        print(json.dumps({"error": str(exc)}, indent=2))
        return 1

    summary["validation_errors"] = validate_evidence(doc)
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
