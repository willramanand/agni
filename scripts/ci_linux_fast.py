"""Run one half of G2. Both Clang patches exercise the backends and sanitizers."""
import argparse
import json
import os
import pathlib
import re
import subprocess
import sys

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST
from test_perf.inventory import parse_ctest_json
from test_perf.scheduler import (
    DEFAULT_HISTORY_PATH,
    load_history,
    plan_fast_jobs,
)

COMMON = set(COMMON_FAST)
SMOKE = set(SMOKE_FAST)
CONTROLS = set(REQUIRED_CONTROLS)


def inventory_raw(command):
    output = subprocess.check_output([*command, "--show-only=json-v1"])
    return json.loads(output)


def inventory(command):
    data = inventory_raw(command)
    tests = data["tests"]
    names = {test["name"] for test in tests}
    if len(names) != len(tests):
        raise SystemExit("Duplicate Fast test names")
    return names


def build_plan(command, *, mode="balanced", history_path=None, outer_slots=2):
    raw = inventory_raw(command)
    entries = parse_ctest_json(raw, config="Fast")
    names = {e.name for e in entries}
    missing = (COMMON | SMOKE | CONTROLS) - names
    if missing:
        raise SystemExit(f"Missing Fast tests: {sorted(missing)}")

    history = None
    if mode != "legacy":
        hpath = pathlib.Path(history_path) if history_path else DEFAULT_HISTORY_PATH
        history = load_history(hpath)

    if mode == "shadow":
        balanced_plan = plan_fast_jobs(
            entries,
            num_jobs=2,
            mode="balanced",
            history=history,
            common=COMMON,
            smoke=SMOKE,
            controls=CONTROLS,
            outer_slots=outer_slots,
        )
        legacy_plan = plan_fast_jobs(
            entries,
            num_jobs=2,
            mode="legacy",
            history=history,
            common=COMMON,
            smoke=SMOKE,
            controls=CONTROLS,
            outer_slots=outer_slots,
        )
        print(
            f"Fast shadow plan: balanced_max={balanced_plan.predicted_max_makespan:.2f}s "
            f"(imbalance={balanced_plan.imbalance_ratio * 100:.1f}%, digest={balanced_plan.plan_digest[:12]}) "
            f"vs legacy_max={legacy_plan.predicted_max_makespan:.2f}s "
            f"(imbalance={legacy_plan.imbalance_ratio * 100:.1f}%)",
            flush=True,
        )
        return legacy_plan

    return plan_fast_jobs(
        entries,
        num_jobs=2,
        mode=mode,
        history=history,
        common=COMMON,
        smoke=SMOKE,
        controls=CONTROLS,
        outer_slots=outer_slots,
    )


def selections(command, *, mode=None, history_path=None, outer_slots=2, plan_out=None):
    effective_mode = mode or os.environ.get("AGNI_FAST_PLAN_MODE", "balanced").strip().lower()
    if effective_mode not in ("balanced", "shadow", "legacy"):
        raise SystemExit(f"Unsupported AGNI_FAST_PLAN_MODE: {effective_mode!r}")

    plan = build_plan(command, mode=effective_mode, history_path=history_path, outer_slots=outer_slots)
    if plan_out:
        out_path = pathlib.Path(plan_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(plan.to_dict(), indent=2, sort_keys=True) + "\n", encoding="utf-8")

    total_names = len(set(plan.assignments[0]) | set(plan.assignments[1]))
    for index, expected_list in enumerate(plan.assignments):
        expected = set(expected_list)
        if not expected.intersection(SMOKE):
            raise SystemExit(f"Fast shard {index} has no compiler smoke coverage")
        pattern = "^(" + "|".join(map(re.escape, sorted(expected))) + ")$"
        selected = [*command, "-R", pattern]
        if inventory(selected) != expected:
            raise SystemExit(f"CTest selection mismatch for Fast shard {index}")
        extra = f", fallback={plan.fallback_reason}" if plan.fallback_reason else ""
        print(
            f"Fast shard {index}: {len(expected)} of {total_names} tests "
            f"(mode={plan.mode}, pred={plan.predicted_job_makespans[index]:.1f}s, "
            f"digest={plan.plan_digest[:12]}{extra})",
            flush=True,
        )
        yield selected


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build")
    parser.add_argument("shard", type=int, choices=(0, 1))
    parser.add_argument(
        "--mode",
        choices=("balanced", "shadow", "legacy"),
        default=None,
        help="Scheduling mode (defaults to AGNI_FAST_PLAN_MODE or balanced).",
    )
    parser.add_argument("--history", default=None, help="Path to duration history JSON.")
    parser.add_argument("--plan-out", default=None, help="Optional path to write frozen plan JSON.")
    parser.add_argument("--dry-run", action="store_true", help="Plan and verify CTest selection without executing.")
    args = parser.parse_args()
    base = ["ctest", "--test-dir", args.build, "-C", "Fast", "-L", "^fast$"]
    commands = list(
        selections(
            base,
            mode=args.mode,
            history_path=args.history,
            outer_slots=2,
            plan_out=args.plan_out,
        )
    )
    if args.dry_run:
        raise SystemExit(0)
    raise SystemExit(subprocess.call([*commands[args.shard], "--no-tests=error", "-j2",
                                      "--output-on-failure"]))
