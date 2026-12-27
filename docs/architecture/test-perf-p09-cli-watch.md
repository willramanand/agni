# Test-Perf P09 — Test Discovery, Filtering, Sharding, Timings, and Watch Mode

> Status — implemented. Reviewed at `63997cf3a`.

## Purpose

Expose explicit test listing, failure-ledger reruns, conservative affected-test
selection, deterministic 1-based sharding, coordinator-owned atomic test
timings, and debounced watch mode on `agni test` while preserving all existing
CLI defaults, `agni owner --list`, and `build`/`check` timing schemas.

## Components

- `src/cli/ProjectOptions.hpp` and `src/cli/ProjectOptions.cpp`: adds `--list`
  (command-routed to preserve `agni owner --list`), `--failed`, `--affected`,
  `--shard K/N`, `--watch`, `--timings PATH`, `--profile-tests`, and
  `--no-cache` with mutual-exclusion validation.
- `src/cli/CliHelp.cpp`: updates `agni help test` within the 80-column help
  limit.
- `src/cli/UnitTestRunner.cpp` and `src/cli/TestCommand.cpp`:
  - `--list`: lists unit tests and integration programs (plain or JSON
    `agni-test-list/1`) without running test bodies.
  - `--failed`: persists `.agni/test-failures.v1` keyed by target/profile;
    retains unresolved failures that were filtered, skipped, or cancelled.
  - `--affected`: compares workspace content hashes against
    `.agni/test-affected-baseline.v1` with conservative full-suite fallback on
    library or manifest edits.
  - `--shard K/N`: deterministic 1-based disjoint sharding over matched units
    and programs.
  - `--timings PATH` / `--profile-tests`: coordinator-owned atomic JSON report
    (`agni-test-timings/1`).
  - `--watch`: content-validated debounced (75 ms / 500 ms cap) watch loop with
    clean `SIGINT`/`SIGTERM` shutdown.

## Verification and Rollback

Verified by `tests/test_tp09_cli_watch.py` and `agni-check_help`. All new flags
are opt-in; default `agni test` behavior is unchanged.
