# Test-Perf P11 — Differential Validation, Qualification, and Rollback

> Status — implemented. Reviewed at `63997cf3a`.

## Purpose

Consolidate cross-phase verification, differential reference comparisons, and
tested rollback/kill-switch paths across Test-Perf P00–P10 before release.

## Reference Modes and Rollback Switches

- Scheduling (`P01`): `--mode=legacy` or `AGNI_FAST_PLAN_MODE=legacy` restores
  sorted lexical alternation.
- Corpus runners (`P02`): `--legacy` or `AGNI_FMT_LEGACY=1` restores per-file
  `@build::embed` compilation; a rotating `@build::embed` control subset always
  runs alongside batched execution.
- In-process sessions & workers (`P03`–`P04`): frontend-only `CompilerTestSession`
  and `agni-test-worker` remain isolated from production `agni`; legacy
  subprocess execution stays intact.
- Fixtures & verdict cache (`P05`, `P07`): `allow_reuse=False`, `mode="off"`,
  and namespace switching disable reuse immediately without deleting user state.
- Application `agni test` (`P08`–`P09`): `--no-cache` bypasses discovery sidecar
  reuse; `--separate-test-bins` bypasses test bundling; all new CLI flags are
  opt-in.

## Verification

Verified by `tests/test_tp11_qualification.py` together with `tests/test_tp00_*`
through `tests/test_tp10_*` across native Windows x64 and Linux x64 builds.
