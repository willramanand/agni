"""CLI for Agni Android Benchmark Comparator & Desktop Runner (QA-05, B01-B22).

Exit codes:
  0  pass
  1  fail
  2  inconclusive
  3  validation error / reject (mismatched CPU family, non-positive values, malformed input)
  4  pending (missing baseline)
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Sequence

from . import DEFAULT_RESAMPLES, DEFAULT_SEED, SCHEMA_FORMAT, SCHEMA_VERSION
from .budgets import BUDGETS
from .comparator import ValidationError, compare_records, export_bundle, load_record_file
from .desktop_runner import run_desktop_suite


def _cmd_compare(args: argparse.Namespace) -> int:
    try:
        baseline = load_record_file(args.baseline, "baseline")
        candidate = load_record_file(args.candidate, "candidate")
        assert candidate is not None
        report = compare_records(
            baseline,
            candidate,
            resamples=args.resamples,
            seed=args.seed,
        )
    except ValidationError as exc:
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
    if verdict == "inconclusive":
        return 2
    return 4


def _cmd_list_budgets(args: argparse.Namespace) -> int:
    payload = [BUDGETS[k].to_dict() for k in sorted(BUDGETS.keys())]
    if args.format == "json":
        sys.stdout.write(json.dumps(payload, indent=2) + "\n")
    else:
        for b in payload:
            sys.stdout.write(f"{b['id']} [{b['gate']}/{b['eval_mode']}] {b['scope']}: {b['summary']}\n")
    return 0


def _cmd_run_desktop(args: argparse.Namespace) -> int:
    return run_desktop_suite(
        baseline_bin=args.baseline_bin,
        candidate_bin=args.candidate_bin,
        repo_root=args.repo_root,
        out_dir=args.out_dir,
        budgets=args.budgets,
        pairs=args.pairs,
        warmups=args.warmups,
        seed=args.seed,
        ndk_path=args.ndk_path,
        runtime_pack=args.runtime_pack,
        include_100k=args.include_100k,
    )


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="bench-comparator", description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    p_cmp = sub.add_parser("compare", help="Compare baseline vs candidate JSON/CSV records")
    p_cmp.add_argument("--baseline", type=Path, default=None, help="Path to baseline JSON or CSV (omit for Pending)")
    p_cmp.add_argument("--candidate", required=True, type=Path, help="Path to candidate JSON or CSV")
    p_cmp.add_argument("--out-dir", type=Path, default=None, help="Directory to export comparison bundle")
    p_cmp.add_argument("--resamples", type=int, default=DEFAULT_RESAMPLES, help="Bootstrap resamples (default 10000)")
    p_cmp.add_argument("--seed", type=int, default=DEFAULT_SEED, help="Bootstrap RNG seed")
    p_cmp.set_defaults(func=_cmd_compare)

    p_list = sub.add_parser("list-budgets", help="List all 22 canonical budgets (B01-B22)")
    p_list.add_argument("--format", choices=("table", "json"), default="table")
    p_list.set_defaults(func=_cmd_list_budgets)

    p_run = sub.add_parser("run-desktop", help="Run real desktop paired benchmarks (B01, B02, B03, B04, B05, B07)")
    p_run.add_argument("--baseline-bin", required=True, type=Path, help="Path to clean baseline agni executable")
    p_run.add_argument("--candidate-bin", required=True, type=Path, help="Path to Android-branch agni executable")
    p_run.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[3], help="Agni repository root")
    p_run.add_argument("--out-dir", required=True, type=Path, help="Output directory for raw runs and comparison bundle")
    p_run.add_argument(
        "--budgets",
        nargs="+",
        default=["B01", "B02", "B03", "B04", "B05", "B07"],
        help="Desktop budgets to run (subset of B01 B02 B03 B04 B05 B07)",
    )
    p_run.add_argument("--pairs", type=int, default=5, help="Measured paired whole runs per case (default 5)")
    p_run.add_argument("--warmups", type=int, default=1, help="Warm-up runs per arm before measurement")
    p_run.add_argument("--seed", type=int, default=620, help="Project generation seed (default 620)")
    p_run.add_argument("--ndk-path", type=Path, default=None, help="Pinned Android NDK path for B04/B05/B07")
    p_run.add_argument("--runtime-pack", type=Path, default=None, help="Android runtime pack root for B05/B07")
    p_run.add_argument("--include-100k", action="store_true", help="Include 100k project size in addition to 10k")
    p_run.set_defaults(func=_cmd_run_desktop)

    args = parser.parse_args(list(argv) if argv is not None else None)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
