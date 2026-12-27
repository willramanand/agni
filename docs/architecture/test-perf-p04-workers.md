# Test-Perf P04 — Persistent Isolated Workers

> Status — implemented. Reviewed at `5511ae998`.

## Purpose

Amortize process startup and immutable frontend initialization across many
qualified test cases while retaining strict OS process isolation, bounded
memory/case lifetimes, and crash containment.

## Components

- `tests/support/TestWorkerMain.cpp` (`agni-test-worker`): test-only binary
  linked to `agni_frontend` and `agni_json_escape`, speaking a binary
  length-prefixed framed protocol (`<u32 len><payload>`, 16 MiB cap) over
  private stdin/stdout pipes (`Ready`, `Run`, `Began`, `Completed`, `Reset`,
  `ResetAck`, `Retire`).
- `scripts/test_perf/worker_pool.py`: coordinator-owned `WorkerPool` and
  `WorkerHandle` enforcing state transitions (`starting -> ready -> busy ->
  resetting -> ready -> retired`), generation fencing, 500-case / 15-minute
  recycling, crash detection and fresh respawn, and guaranteed process-tree
  teardown.

## Verification and Rollback

Verified by `tests/test_tp04_workers.py` (protocol bounds/truncation, 260-case
randomized order-independence stress with recycling, mid-batch crash recovery).
Rollback: bypass `WorkerPool` and invoke isolated per-case subprocesses.
