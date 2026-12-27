# Test-Perf P08 — Incremental Agni Test Compilation

> Status — implemented. Reviewed at `63997cf3a`.

## Purpose

Eliminate redundant test discovery subprocess launches on unchanged binaries and
isolate test-mode warm daemon keys from ordinary shipping builds while
preserving complete visibility of unimported test modules and bundle equivalence.

## Components

- `src/cli/UnitTestRunner.cpp`: associates a content-addressed discovery sidecar
  (`<binary>.agni-test-list.v1`) keyed by the exact hash of the built test
  binary. On an unchanged binary hit (unless `--no-cache` or `--no-incremental`),
  test discovery skips launching `--agni-test-list` and records
  `test_discovery` with `cache_hit: true`, while still executing all selected
  tests.
- `src/driver/WarmRecheck.cpp`: separates `test_build` and `bench_build` domains
  in `BuildWarmKey` and hashes the content of `m_TestModulesPath` (never its
  temporary path), keeping test-only items strictly isolated from ordinary
  builds and allowing opt-in warm test reuse via `AGNI_EXPERIMENTAL_WARM_TEST=1`.

## Verification and Rollback

Verified by `tests/test_tp08_incremental_test.py` (discovery hit/miss,
`--no-cache` bypass, unimported failing test module invalidation, tag update,
and bundled vs `--separate-test-bins` parity). Rollback: pass `--no-cache` or
`--no-incremental` to force fresh `--agni-test-list` discovery.
