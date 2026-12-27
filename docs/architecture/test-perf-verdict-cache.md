# Test-Perf P07 — Content-Addressed Local Test Verdict Cache

> Status — implemented. Reviewed at `5c17f9e39`.

## Purpose

Permit opt-in local reuse of certified deterministic test passes only when all
four behavioral key groups match, while keeping default application execution
fresh and preventing stale or cross-trust hits.

## Components

- `scripts/test_perf/verdict_cache.py`:
  - `ELIGIBLE_FAMILIES` and `INELIGIBLE_CLASSES`: strict allowlist excluding
    codegen, native runtime, default user application tests, fuzz, concurrency,
    sanitizer, debugger, cache-transition, performance, and failed/skipped runs.
  - `VerdictKeyInputs`: canonical length-delimited SHA-256 over identity/oracle,
    toolchain/target/profile/sanitizer, source/fixture/absence/env, and
    execution/isolation/policy/namespace groups.
  - `LocalVerdictCache`: supports `off`, `observe`, `verify`, and `use` modes,
    atomic temp-file publication, corrupt-record fail-closed handling, 5%
    rotating-epoch deterministic audit sampling, and bounded 1 GiB / 14-day
    eviction.

## Verification and Rollback

Verified by `tests/test_tp07_verdict_cache.py`. Rollback: switch `mode="off"` or
bump `namespace` to invalidate stored verdicts immediately.
