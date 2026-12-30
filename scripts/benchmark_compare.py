#!/usr/bin/env python3
"""Statistical benchmark comparison and B01-B15 budget adjudication (Design §§13.2-13.3).

Computes median paired slowdown, nearest-rank p95, and seeded 10,000-resample
bootstrap 95% confidence intervals, adjudicates Pass/Fail/Inconclusive against
upper/lower bounds, enforces B01-B15 budget rules, and exports:
  baseline.json, candidate.json, samples.csv, comparison.json

Exit codes:
  0  all benchmarks passed
  1  at least one benchmark failed (regression CI lower bound > upper bound)
  2  no failures, at least one benchmark inconclusive (CI straddles upper bound)
  3  validation error (missing baseline, wrong arch, changed fixture hash, zero time, malformed samples)
"""

from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import random
import statistics
import sys
from typing import Any

SCHEMA_VERSION = 1
SCHEMA_FORMAT = "agni-benchmark-compare/1"
DEFAULT_RESAMPLES = 10_000
DEFAULT_SEED = 20261230

# Canonical B01-B15 budget table (§13.2-13.3).
BUDGET_RULES: dict[str, dict[str, Any]] = {
    "B01": {"id": "B01", "name": "established-source-check", "metric_kind": "wall_ms", "upper_bound": 1.02, "abs_allowance": 2.0, "p95_upper_bound": 1.05, "p95_abs_allowance": 5.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B02": {"id": "B02", "name": "established-warm-noop", "metric_kind": "wall_ms", "upper_bound": 1.05, "abs_allowance": 1.0, "p95_upper_bound": 1.10, "p95_abs_allowance": 3.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B03": {"id": "B03", "name": "established-clean-dev-o2", "metric_kind": "wall_ms", "upper_bound": 1.03, "abs_allowance": 0.0, "p95_upper_bound": 1.06, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B04": {"id": "B04", "name": "established-leaf-api-edit", "metric_kind": "wall_ms", "upper_bound": 1.03, "abs_allowance": 3.0, "p95_upper_bound": 1.07, "p95_abs_allowance": 6.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B05": {"id": "B05", "name": "cross-arm64-object-only", "metric_kind": "wall_ms", "upper_bound": 1.03, "abs_allowance": 2.0, "p95_upper_bound": 1.06, "p95_abs_allowance": 4.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B06": {"id": "B06", "name": "sdk-resolution-warm", "metric_kind": "wall_ms", "upper_bound": 1.05, "abs_allowance": 5.0, "p95_upper_bound": 1.10, "p95_abs_allowance": 5.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "structural-hard"},
    "B07": {"id": "B07", "name": "cross-link-orchestration", "metric_kind": "wall_ms", "upper_bound": 1.10, "abs_allowance": 15.0, "p95_upper_bound": 1.15, "p95_abs_allowance": 20.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "invocation-hard"},
    "B08": {"id": "B08", "name": "cross-project-warm-noop", "metric_kind": "wall_ms", "upper_bound": 1.05, "abs_allowance": 10.0, "p95_upper_bound": 1.10, "p95_abs_allowance": 10.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "structural-hard"},
    "B09": {"id": "B09", "name": "host-resource-consumption", "metric_kind": "bytes", "upper_bound": 1.08, "abs_allowance": 0.0, "p95_upper_bound": 1.08, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 1, "unit": "bytes", "gate": "hard-after-repeat"},
    "B10": {"id": "B10", "name": "arm64-native-compiler", "metric_kind": "wall_ms", "upper_bound": 1.05, "abs_allowance": 3.0, "p95_upper_bound": 1.10, "p95_abs_allowance": 6.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard-after-baseline"},
    "B11": {"id": "B11", "name": "arm64-o2-scalar-neon-twins", "metric_kind": "wall_ms", "upper_bound": 1.15, "abs_allowance": 0.0, "p95_upper_bound": 1.30, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "investigation"},
    "B12": {"id": "B12", "name": "arm64-native-vs-cross-parity", "metric_kind": "wall_ms", "upper_bound": 1.05, "abs_allowance": 0.0, "p95_upper_bound": 1.05, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "outputs-hard"},
    "B13": {"id": "B13", "name": "runtime-regression-geomean", "metric_kind": "wall_ms", "upper_bound": 1.03, "abs_allowance": 0.0, "p95_upper_bound": 1.07, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "hard"},
    "B14": {"id": "B14", "name": "veyl-native-and-split-sdk", "metric_kind": "wall_ms", "upper_bound": 1.10, "abs_allowance": 0.0, "p95_upper_bound": 1.10, "p95_abs_allowance": 0.0, "lower_bound": 0.95, "min_pairs": 5, "unit": "ms", "gate": "structural-hard"},
    "B15": {"id": "B15", "name": "mixed-target-daemon-rss", "metric_kind": "bytes", "upper_bound": 1.10, "abs_allowance": 32 * 1024 * 1024, "p95_upper_bound": 1.10, "p95_abs_allowance": 32 * 1024 * 1024, "lower_bound": 0.95, "min_pairs": 1, "unit": "bytes", "gate": "hard-after-leak-diagnosis"},
}


class ComparisonError(ValueError):
    """Typed validation error carrying a stable reason code."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


def normalize_arch(raw: Any) -> str:
    if not isinstance(raw, str) or not raw.strip():
        raise ComparisonError("wrong_architecture", f"missing or invalid architecture: {raw!r}")
    low = raw.strip().lower()
    mapping = {
        "x86_64": "x86_64",
        "amd64": "x86_64",
        "x64": "x86_64",
        "aarch64": "aarch64",
        "arm64": "aarch64",
    }
    return mapping.get(low, low)


def validate_samples(values: Any, *, label: str) -> list[float]:
    if not isinstance(values, list) or not values:
        raise ComparisonError("malformed_samples", f"{label}: samples must be a non-empty list")
    cleaned: list[float] = []
    for idx, val in enumerate(values):
        if isinstance(val, bool) or not isinstance(val, (int, float)):
            raise ComparisonError("malformed_samples", f"{label}[{idx}]: expected number, got {val!r}")
        fval = float(val)
        if not math.isfinite(fval):
            raise ComparisonError("malformed_samples", f"{label}[{idx}]: non-finite sample {val!r}")
        if fval <= 0.0:
            raise ComparisonError("zero_or_negative_time", f"{label}[{idx}]: sample must be > 0, got {val!r}")
        cleaned.append(fval)
    return cleaned


def nearest_rank_p95(values: list[float]) -> float:
    if not values:
        raise ComparisonError("malformed_samples", "nearest_rank_p95 requires non-empty samples")
    ordered = sorted(values)
    idx = max(0, min(len(ordered) - 1, math.ceil(0.95 * len(ordered)) - 1))
    return ordered[idx]


def paired_slowdown_ratios(baseline: list[float], candidate: list[float], *, label: str = "metric") -> list[float]:
    if len(baseline) != len(candidate):
        raise ComparisonError(
            "malformed_samples",
            f"{label}: paired sample length mismatch (baseline={len(baseline)}, candidate={len(candidate)})",
        )
    if not baseline:
        raise ComparisonError("malformed_samples", f"{label}: no samples supplied")
    return [c / b for b, c in zip(baseline, candidate, strict=True)]


def bootstrap_median_ci95(
    ratios: list[float],
    *,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
) -> tuple[float, float]:
    """Seeded percentile bootstrap 95% CI of the median paired slowdown."""
    if not ratios:
        raise ComparisonError("malformed_samples", "bootstrap requires non-empty ratios")
    if resamples < 100:
        raise ComparisonError("malformed_samples", f"resamples must be >= 100, got {resamples}")
    if len(ratios) == 1:
        return ratios[0], ratios[0]
    rng = random.Random(seed)
    n = len(ratios)
    medians: list[float] = []
    for _ in range(resamples):
        draw = [ratios[rng.randrange(n)] for _ in range(n)]
        medians.append(float(statistics.median(draw)))
    medians.sort()
    lo_idx = max(0, int(math.floor(0.025 * resamples)))
    hi_idx = min(resamples - 1, int(math.ceil(0.975 * resamples)) - 1)
    return medians[lo_idx], medians[hi_idx]


def adjudicate_bounds(
    ci_low: float,
    ci_high: float,
    *,
    upper_bound: float,
    lower_bound: float | None = None,
) -> tuple[str, bool, str]:
    """Adjudicate Pass / Fail / Inconclusive from 95% bootstrap CI bounds."""
    improvement = lower_bound is not None and ci_high < lower_bound
    if ci_low > upper_bound:
        return "fail", False, f"ci95_low ({ci_low:.6f}) > upper_bound ({upper_bound:.6f})"
    if ci_high <= upper_bound:
        note = "improvement detected" if improvement else "within budget"
        return "pass", improvement, f"ci95_high ({ci_high:.6f}) <= upper_bound ({upper_bound:.6f}) ({note})"
    return (
        "inconclusive",
        False,
        f"ci95 [{ci_low:.6f}, {ci_high:.6f}] straddles upper_bound ({upper_bound:.6f})",
    )


def _validate_record_shape(record: Any, role: str) -> dict[str, Any]:
    if record is None:
        code = "missing_baseline" if role == "baseline" else "malformed_samples"
        raise ComparisonError(code, f"missing {role} record")
    if not isinstance(record, dict):
        raise ComparisonError("malformed_samples", f"{role}: root must be a JSON object")
    benchmarks = record.get("benchmarks")
    if not isinstance(benchmarks, dict) or not benchmarks:
        raise ComparisonError("malformed_samples", f"{role}: 'benchmarks' must be a non-empty object")
    arch = normalize_arch(record.get("architecture"))
    fixture_sha = record.get("fixture_sha256")
    if not isinstance(fixture_sha, str) or not fixture_sha.strip():
        raise ComparisonError("changed_fixture_hash", f"{role}: missing 'fixture_sha256'")
    return {
        "architecture": arch,
        "fixture_sha256": fixture_sha.strip(),
        "benchmarks": benchmarks,
    }


def _extract_benchmark_entry(entry: Any, label: str) -> tuple[list[float], str | None, str | None, str, str | None]:
    if not isinstance(entry, dict):
        raise ComparisonError("malformed_samples", f"{label}: benchmark entry must be an object")
    samples = validate_samples(entry.get("samples"), label=label)
    arch = normalize_arch(entry["architecture"]) if "architecture" in entry else None
    fixture = entry.get("fixture_sha256")
    if "fixture_sha256" in entry and (not isinstance(fixture, str) or not fixture.strip()):
        raise ComparisonError("changed_fixture_hash", f"{label}: invalid fixture_sha256")
    unit = str(entry.get("unit", "ms"))
    budget_id = entry.get("budget_id")
    if budget_id is not None and not isinstance(budget_id, str):
        raise ComparisonError("malformed_samples", f"{label}: budget_id must be a string")
    return samples, arch, fixture.strip() if isinstance(fixture, str) else None, unit, budget_id


def compare_records(
    baseline: Any,
    candidate: Any,
    *,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
    budgets: dict[str, dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """Validate and statistically compare baseline vs candidate benchmark records."""
    b_norm = _validate_record_shape(baseline, "baseline")
    c_norm = _validate_record_shape(candidate, "candidate")

    if b_norm["architecture"] != c_norm["architecture"]:
        raise ComparisonError(
            "wrong_architecture",
            f"architecture mismatch: baseline={b_norm['architecture']!r} vs candidate={c_norm['architecture']!r}",
        )
    if b_norm["fixture_sha256"] != c_norm["fixture_sha256"]:
        raise ComparisonError(
            "changed_fixture_hash",
            f"fixture hash mismatch: baseline={b_norm['fixture_sha256']!r} vs candidate={c_norm['fixture_sha256']!r}",
        )

    rules = budgets if budgets is not None else BUDGET_RULES
    b_map = b_norm["benchmarks"]
    c_map = c_norm["benchmarks"]
    all_ids = sorted(c_map.keys())
    if not all_ids:
        raise ComparisonError("malformed_samples", "candidate has no benchmarks")

    results: list[dict[str, Any]] = []
    csv_rows: list[dict[str, Any]] = []

    for offset, bench_id in enumerate(all_ids):
        if bench_id not in b_map:
            raise ComparisonError("missing_baseline", f"missing baseline entry for benchmark {bench_id!r}")
        b_samples, b_arch, b_fix, b_unit, b_budget = _extract_benchmark_entry(b_map[bench_id], f"baseline.{bench_id}")
        c_samples, c_arch, c_fix, c_unit, c_budget = _extract_benchmark_entry(c_map[bench_id], f"candidate.{bench_id}")

        if b_arch and c_arch and b_arch != c_arch:
            raise ComparisonError(
                "wrong_architecture",
                f"{bench_id}: architecture mismatch ({b_arch!r} vs {c_arch!r})",
            )
        if b_fix and c_fix and b_fix != c_fix:
            raise ComparisonError(
                "changed_fixture_hash",
                f"{bench_id}: fixture hash mismatch ({b_fix!r} vs {c_fix!r})",
            )

        budget_id = c_budget or b_budget or (bench_id if bench_id in rules else None)
        rule = rules.get(budget_id) if budget_id else None
        upper_bound = float(rule["upper_bound"]) if rule else 1.05
        abs_allowance = float(rule.get("abs_allowance", 0.0)) if rule else 0.0
        lower_bound = float(rule["lower_bound"]) if rule else 0.95
        budget_name = rule["name"] if rule else bench_id
        unit = c_unit or b_unit or (rule["unit"] if rule else "ms")

        baseline_median = float(statistics.median(b_samples))
        candidate_median = float(statistics.median(c_samples))
        effective_upper_bound = upper_bound
        if abs_allowance > 0.0 and baseline_median > 0.0:
            effective_upper_bound = max(upper_bound, (baseline_median + abs_allowance) / baseline_median)

        ratios = paired_slowdown_ratios(b_samples, c_samples, label=bench_id)
        median_ratio = float(statistics.median(ratios))
        p95_ratio = nearest_rank_p95(ratios)
        ci_low, ci_high = bootstrap_median_ci95(ratios, resamples=resamples, seed=seed + offset)
        verdict, improvement, reason = adjudicate_bounds(
            ci_low, ci_high, upper_bound=effective_upper_bound, lower_bound=lower_bound
        )

        results.append({
            "id": bench_id,
            "budget_id": budget_id,
            "budget_name": budget_name,
            "unit": unit,
            "n_pairs": len(ratios),
            "baseline_median": baseline_median,
            "candidate_median": candidate_median,
            "median_delta": candidate_median - baseline_median,
            "baseline_p95": nearest_rank_p95(b_samples),
            "candidate_p95": nearest_rank_p95(c_samples),
            "paired_slowdown_median": median_ratio,
            "paired_slowdown_p95": p95_ratio,
            "ci95_low": ci_low,
            "ci95_high": ci_high,
            "resamples": resamples,
            "seed": seed + offset,
            "upper_bound": upper_bound,
            "abs_allowance": abs_allowance,
            "effective_upper_bound": effective_upper_bound,
            "lower_bound": lower_bound,
            "improvement_detected": improvement,
            "verdict": verdict,
            "reason": reason,
        })

        for pair_idx, (bv, cv, rv) in enumerate(zip(b_samples, c_samples, ratios, strict=True)):
            csv_rows.append({
                "benchmark_id": bench_id,
                "budget_id": budget_id or "",
                "pair_index": pair_idx,
                "baseline_value": bv,
                "candidate_value": cv,
                "paired_ratio": rv,
                "unit": unit,
            })

    verdicts = {r["verdict"] for r in results}
    if "fail" in verdicts:
        overall = "fail"
    elif "inconclusive" in verdicts:
        overall = "inconclusive"
    else:
        overall = "pass"

    return {
        "schema_version": SCHEMA_VERSION,
        "format": SCHEMA_FORMAT,
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "architecture": c_norm["architecture"],
        "fixture_sha256": c_norm["fixture_sha256"],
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
        },
        "results": results,
        "_samples_rows": csv_rows,
    }


def export_bundle(
    out_dir: Path,
    baseline: dict[str, Any],
    candidate: dict[str, Any],
    report: dict[str, Any],
) -> dict[str, Path]:
    """Write baseline.json, candidate.json, samples.csv, and comparison.json."""
    out = out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    paths = {
        "baseline": out / "baseline.json",
        "candidate": out / "candidate.json",
        "samples": out / "samples.csv",
        "comparison": out / "comparison.json",
    }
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
                "unit",
            ],
        )
        writer.writeheader()
        writer.writerows(csv_rows)

    public_report = {k: v for k, v in report.items() if k != "_samples_rows"}
    paths["comparison"].write_text(json.dumps(public_report, indent=2) + "\n", encoding="utf-8")
    return paths


def _load_json(path: Path, role: str) -> Any:
    if not path.is_file():
        code = "missing_baseline" if role == "baseline" else "malformed_samples"
        raise ComparisonError(code, f"missing {role} file: {path}")
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ComparisonError("malformed_samples", f"invalid {role} JSON in {path}: {exc}") from exc


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--baseline", required=True, type=Path, help="Path to baseline.json")
    parser.add_argument("--candidate", required=True, type=Path, help="Path to candidate.json")
    parser.add_argument("--out-dir", type=Path, help="Directory to export baseline.json/candidate.json/samples.csv/comparison.json")
    parser.add_argument("--resamples", type=int, default=DEFAULT_RESAMPLES, help="Bootstrap resample count (default 10000)")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help="Seed for deterministic bootstrap resampling")
    args = parser.parse_args(argv)

    try:
        baseline = _load_json(args.baseline, "baseline")
        candidate = _load_json(args.candidate, "candidate")
        report = compare_records(baseline, candidate, resamples=args.resamples, seed=args.seed)
    except ComparisonError as exc:
        err = {
            "schema_version": SCHEMA_VERSION,
            "format": SCHEMA_FORMAT,
            "overall_verdict": "error",
            "error_code": exc.code,
            "error": str(exc),
        }
        sys.stderr.write(json.dumps(err, indent=2) + "\n")
        return 3

    if args.out_dir:
        export_bundle(args.out_dir, baseline, candidate, report)
    public_report = {k: v for k, v in report.items() if k != "_samples_rows"}
    sys.stdout.write(json.dumps(public_report, indent=2) + "\n")
    verdict = report["overall_verdict"]
    if verdict == "pass":
        return 0
    if verdict == "fail":
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
