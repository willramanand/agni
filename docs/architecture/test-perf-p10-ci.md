# Test-Perf P10 — Distributed Execution and CI Aggregation

> Status — implemented. Reviewed at `63997cf3a`.

## Purpose

Provide an independent CI aggregation gate that verifies every planned test
obligation across shards and fails closed on lost lanes, mixed commits, stale
plans, duplicate replicas, cancelled jobs, or unapproved skips.

## Components

- `scripts/test_perf/ci_aggregate.py`: consumes a frozen schedule plan and
  per-lane result JSON reports, checks commit SHA and plan digest consistency,
  verifies exact per-lane obligation multisets, rejects unapproved skips and
  incomplete lanes, and emits `agni-ci-aggregate/1` with critical-path wall
  time, summed runner-minutes, and imbalance metrics.
- Integrates directly with `scripts/ci_linux_fast.py --plan-out`.

## Verification and Rollback

Verified by `tests/test_tp10_ci.py` (clean aggregation plus lost-lane,
mixed-commit, stale-plan, cancelled-lane, duplicate-replica, unapproved-skip,
and failing-test fault injections). Rollback: invoke CTest shards directly with
`scripts/ci_linux_fast.py --mode=legacy`.
