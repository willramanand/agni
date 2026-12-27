"""Test-Perf P00: Paired AB/BA benchmark runner with process-tree timing and evidence output."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import random
import subprocess
import time
from typing import Any

from test_perf.evidence import empty_evidence, summarize_paired_samples, validate_evidence


def _run_timed(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> tuple[int, float]:
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=env, capture_output=True, text=True)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    return proc.returncode, elapsed_ms


def run_paired_benchmark(
    *,
    phase: str,
    experiment: str,
    workload_id: str,
    base_cmd: list[str],
    cand_cmd: list[str],
    base_env: dict[str, str] | None = None,
    cand_env: dict[str, str] | None = None,
    cwd: Path | None = None,
    pairs: int = 3,
    seed: int = 20261226,
) -> dict[str, Any]:
    """Run randomized balanced AB/BA pairs and return a validated `agni-test-evidence/1` record."""
    ev = empty_evidence(phase, experiment, workload_id)
    ev["status"] = "completed"
    ev["host"] = {
        "os": f"{platform.system()} {platform.release()} ({platform.machine()})",
        "cpu": platform.processor() or os.cpu_count(),
        "memory_bytes": None,
        "toolchain": None,
    }
    rng = random.Random(seed)
    orders = ["AB" if i % 2 == 0 else "BA" for i in range(pairs)]
    rng.shuffle(orders)

    paired_samples: list[dict[str, Any]] = []
    excluded: list[dict[str, Any]] = []
    for idx, order in enumerate(orders):
        if order == "AB":
            b_rc, b_ms = _run_timed(base_cmd, cwd=cwd, env=base_env)
            c_rc, c_ms = _run_timed(cand_cmd, cwd=cwd, env=cand_env)
        else:
            c_rc, c_ms = _run_timed(cand_cmd, cwd=cwd, env=cand_env)
            b_rc, b_ms = _run_timed(base_cmd, cwd=cwd, env=base_env)
        sample = {
            "pair_id": idx,
            "order": order,
            "base_ms": round(b_ms, 3),
            "cand_ms": round(c_ms, 3),
            "base_rc": b_rc,
            "cand_rc": c_rc,
        }
        if b_rc != 0 or c_rc != 0:
            excluded.append({**sample, "reason": "nonzero_exit"})
        else:
            paired_samples.append(sample)

    ev["paired_samples"] = paired_samples
    ev["excluded_pairs"] = excluded
    if paired_samples and not excluded:
        ev["summary"] = summarize_paired_samples(paired_samples)
        ev["accounting"] = {
            "selected": len(paired_samples),
            "fresh_pass": len(paired_samples),
            "fresh_fail": 0,
            "skipped": 0,
            "reused": 0,
            "infra_error": 0,
            "cancelled": 0,
            "unstarted": 0,
        }
        ev["comparison"] = {"missing": 0, "unexpected": 0, "mismatches": 0}
        ev["decision"] = "adopt"
    else:
        ev["accounting"] = {
            "selected": len(orders),
            "fresh_pass": len(paired_samples),
            "fresh_fail": len(excluded),
            "skipped": 0,
            "reused": 0,
            "infra_error": 0,
            "cancelled": 0,
            "unstarted": 0,
        }
        ev["comparison"] = {"missing": 0, "unexpected": 0, "mismatches": len(excluded)}
        ev["decision"] = "blocked"
    return ev


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--phase", required=True)
    ap.add_argument("--experiment", required=True)
    ap.add_argument("--workload", default="B00")
    ap.add_argument("--pairs", type=int, default=3)
    ap.add_argument("--seed", type=int, default=20261226)
    ap.add_argument("--out", required=True)
    ap.add_argument("--base", nargs="+", required=True)
    ap.add_argument("--cand", nargs="+", required=True)
    args = ap.parse_args()
    ev = run_paired_benchmark(
        phase=args.phase,
        experiment=args.experiment,
        workload_id=args.workload,
        base_cmd=args.base,
        cand_cmd=args.cand,
        pairs=args.pairs,
        seed=args.seed,
    )
    errs = validate_evidence(ev)
    if errs:
        raise SystemExit(f"evidence validation failed: {errs}")
    Path(args.out).write_text(json.dumps(ev, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return 0 if ev["decision"] != "blocked" else 1


if __name__ == "__main__":
    raise SystemExit(main())
