# Test-Perf P00 — Profiling, Inventory, and Accounting

> Status — implemented. Reviewed at `3886a422c`.

## Purpose

Establish independent test inventory export, inner case enumeration, strict
obligation accounting, and paired statistical evidence tooling before altering
scheduling or harness execution.

## Components

- `scripts/test_perf/inventory.py`: parses `ctest --show-only=json-v1` into
  typed `TestIdentity` / `CTestEntry` records (excluding opaque CTest indices),
  detects duplicate names, and freezes the `ISOLATED_FRESH_ONLY` registry.
- `scripts/test_perf/accounting.py`: enforces disjoint planning and terminal
  outcome invariants (`AccountingSummary`), two-job and N-job multiset
  obligation verification (`verify_two_jobs`, `verify_n_jobs`), and per-attempt
  reconciliation (`reconcile_obligations`).
- `scripts/test_perf/evidence.py` and `scripts/test_perf/benchmark.py`: paired
  AB/BA runner and 10,000-resample bootstrap 95% confidence interval manifest
  emitter (`agni-test-evidence/1`).
- Inner case enumeration (`--list-cases` JSON) in `tests/test_fmt.py` and
  `tests/test_lc4_safety_lint.py`.

## Verification and Rollback

Verified by `tests/test_tp00_inventory.py`. Because P00 is purely additive
tooling and `--list-cases` flags, rollback is trivial: invoke CTest and test
harnesses without `--list-cases` or `scripts/test_perf/benchmark.py`.
