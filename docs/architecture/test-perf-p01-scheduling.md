# Test-Perf P01 — Deterministic Duration-Based Scheduling

> Status — implemented. Reviewed at `3886a422c`.

## Purpose

Shorten the slowest required Linux Fast job at fixed two-job capacity while
preserving every test obligation, mandatory Clang-variant duplicate (`COMMON`),
compiler smoke guarantee (`SMOKE`), control test, dependency/fixture coupling,
and post-test stage (`std-policy`, `perf-gate`).

## Design

- `scripts/test_perf/history.json`: versioned duration table storing median and
  p90 timings for Linux Fast tests and trailing per-job post-stages.
- `scripts/test_perf/scheduler.py`: computes `median + 0.25 * max(0, p90 - median)`
  scores, builds coupled fixture/dependency groups, simulates CTest `-j2`
  slot/processor/serial/lock makespan, runs bounded deterministic refinement
  moves, checks obligations via `verify_two_jobs` / `verify_n_jobs`, and emits
  an immutable SHA-256 plan digest.
- `scripts/ci_linux_fast.py`: integrates `plan_fast_jobs` with
  `--mode={balanced,shadow,legacy}` (or `AGNI_FAST_PLAN_MODE`), re-queries CTest
  JSON to verify exact selected test parity before execution, and falls back to
  deterministic lexical alternation if history is missing or corrupt.

## Verification and Rollback

Verified by `tests/test_tp01_scheduling.py` (historical imbalance reduction,
shuffled inventory stability, `PYTHONHASHSEED` determinism, fixture/pin
constraints, missing-history fallback, and live `ci_linux_fast.py --dry-run`).
Rollback: pass `--mode=legacy` or set `AGNI_FAST_PLAN_MODE=legacy`.
