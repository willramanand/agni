# Test-Perf P05 — Immutable Shared Fixtures and Resource Admission

> Status — implemented. Reviewed at `5511ae998`.

## Purpose

Prepare expensive test fixtures once per compatible recipe key with atomic
immutable publication and verified mutable copies, while preventing nested
parallelism deadlocks and host oversubscription.

## Components

- `scripts/test_perf/fixtures.py`: `FixtureRecipe` and `FixtureRegistry`
  providing content-addressed keys, single-producer atomic staging/publish,
  SHA-256 tree verification rejecting symlinks and path traversal, read-only
  shared roots, and verified mutable workspace clones (never writable hard
  links).
- `scripts/test_perf/admission.py`: `ResourceAdmission` making a single atomic
  admission decision across CPU permits, estimated peak memory, canonical-sorted
  exclusive locks, `RUN_SERIAL` barriers, and oversized-job serial fallback.

## Verification and Rollback

Verified by `tests/test_tp05_fixtures.py` (8-thread single-producer contention,
mutable isolation, producer failure cleanup, canonical lock deadlock prevention,
oversized serial fallback). Rollback: pass `allow_reuse=False` per fixture
recipe to rebuild freshly per test.
