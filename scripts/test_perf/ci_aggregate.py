"""Test-Perf P10: Independent CI lane aggregator with exact multiset obligation reconciliation."""

from __future__ import annotations

import argparse
from collections import Counter
import json
from pathlib import Path
import sys
from typing import Any, Iterable, Sequence

SCHEMA_AGGREGATE = "agni-ci-aggregate/1"
VALID_TERMINAL = frozenset({"fresh_pass", "fresh_fail", "skipped", "infra_error", "cancelled", "unstarted"})


def aggregate_ci_lanes(
    plan: dict[str, Any],
    lane_reports: Sequence[dict[str, Any]],
    *,
    expected_commit: str,
    allowed_skips: Iterable[str] = ("editor-grammars",),
) -> dict[str, Any]:
    """Reconcile all planned CI shards against actual lane reports (Test-Perf P10 / V28).

    Fails closed on:
    - lost/missing lanes or duplicate lane indices
    - mixed commit SHAs or stale plan digests
    - cancelled / timed-out / non-completed lane status
    - missing obligations, unexpected tests, duplicate replicas, unapproved skips, or any failure
    """
    errors: list[str] = []
    allowed_skip_set = set(allowed_skips)

    plan_digest = str(plan.get("plan_digest", ""))
    assignments: list[list[str]] = list(plan.get("assignments") or [])
    num_jobs = int(plan.get("num_jobs", len(assignments)))
    if not plan_digest or len(assignments) != num_jobs or num_jobs < 1:
        errors.append("invalid or incomplete frozen plan")

    seen_lanes: dict[int, dict[str, Any]] = {}
    for rep in lane_reports:
        idx = rep.get("lane_index")
        if not isinstance(idx, int) or idx < 0 or idx >= num_jobs:
            errors.append(f"invalid lane_index: {idx!r}")
            continue
        if idx in seen_lanes:
            errors.append(f"duplicate report for lane {idx}")
            continue
        seen_lanes[idx] = rep

    missing_lanes = [j for j in range(num_jobs) if j not in seen_lanes]
    if missing_lanes:
        errors.append(f"lost CI lane(s): {missing_lanes}")

    lane_durations: list[float] = []
    totals = Counter[str]()
    failed_obligations: list[str] = []

    for j in range(num_jobs):
        rep = seen_lanes.get(j)
        if rep is None:
            continue
        if rep.get("commit") != expected_commit:
            errors.append(f"lane {j} commit mismatch: {rep.get('commit')!r} != {expected_commit!r}")
        if rep.get("plan_digest") != plan_digest:
            errors.append(f"lane {j} stale plan_digest: {rep.get('plan_digest')!r} != {plan_digest!r}")
        lane_status = rep.get("lane_status", "unknown")
        if lane_status != "completed":
            errors.append(f"lane {j} did not complete cleanly: status={lane_status!r}")

        dur = float(rep.get("elapsed_seconds", 0.0))
        lane_durations.append(dur)

        planned_for_lane = assignments[j] if j < len(assignments) else []
        planned_counts = Counter(planned_for_lane)
        observed_list = rep.get("results") or []
        observed_counts: Counter[str] = Counter()

        for item in observed_list:
            name = str(item.get("name", ""))
            status = str(item.get("status", "unknown"))
            observed_counts[name] += 1
            if status not in VALID_TERMINAL:
                errors.append(f"lane {j} invalid status {status!r} for {name}")
                totals["infra_error"] += 1
                failed_obligations.append(f"lane{j}:{name}({status})")
                continue
            totals[status] += 1
            if status == "skipped" and name not in allowed_skip_set:
                errors.append(f"lane {j} unapproved skip: {name}")
                failed_obligations.append(f"lane{j}:{name}(unapproved_skip)")
            elif status not in ("fresh_pass", "skipped"):
                failed_obligations.append(f"lane{j}:{name}({status})")

        missing_tests = planned_counts - observed_counts
        unexpected_tests = observed_counts - planned_counts
        if missing_tests:
            errors.append(f"lane {j} missing obligations: {dict(missing_tests)}")
        if unexpected_tests:
            errors.append(f"lane {j} unexpected or duplicate obligations: {dict(unexpected_tests)}")

    if failed_obligations:
        errors.append(f"failed obligations ({len(failed_obligations)}): {failed_obligations[:10]}")

    max_wall = max(lane_durations) if lane_durations else 0.0
    min_wall = min(lane_durations) if lane_durations else 0.0
    sum_runner_sec = sum(lane_durations)
    imbalance = (max_wall - min_wall) / max_wall if max_wall > 0.0 else 0.0

    return {
        "schema": SCHEMA_AGGREGATE,
        "commit": expected_commit,
        "plan_digest": plan_digest,
        "num_jobs": num_jobs,
        "passed": len(errors) == 0,
        "errors": errors,
        "totals": {
            "fresh_pass": totals["fresh_pass"],
            "fresh_fail": totals["fresh_fail"],
            "skipped": totals["skipped"],
            "infra_error": totals["infra_error"],
            "cancelled": totals["cancelled"],
            "unstarted": totals["unstarted"],
        },
        "critical_path_seconds": round(max_wall, 3),
        "runner_minutes": round(sum_runner_sec / 60.0, 3),
        "imbalance_ratio": round(imbalance, 4),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Aggregate and verify Agni CI test lane reports.")
    parser.add_argument("--plan", required=True, help="Frozen plan JSON path.")
    parser.add_argument("--commit", required=True, help="Expected git commit SHA.")
    parser.add_argument("--lanes", nargs="+", required=True, help="Lane report JSON files.")
    parser.add_argument("--out", default=None, help="Optional output aggregate JSON path.")
    args = parser.parse_args(argv)

    plan = json.loads(Path(args.plan).read_text(encoding="utf-8"))
    lanes = [json.loads(Path(p).read_text(encoding="utf-8")) for p in args.lanes]
    agg = aggregate_ci_lanes(plan, lanes, expected_commit=args.commit)
    rendered = json.dumps(agg, indent=2, sort_keys=True) + "\n"
    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(rendered, encoding="utf-8")
    print(rendered, end="")
    return 0 if agg["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
