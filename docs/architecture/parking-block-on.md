# Parking `task::block_on` and Non-Blocking Leaves (`L10.2` / `D6.2`)

> Status — implemented. Reviewed at `af9e6f286`.

Design note for **L10.2** ([roadmap](language-simplification-roadmap.md#9-phase-6--async-and-concurrency),
[D6.2](lang-review/04-async-concurrency.md#c2-taskblock_on-busy-poll),
[async architecture](async.md)).

## Problem

1. `std::task::block_on` previously polled `Operation.poll` in a tight `while (true)`
   loop using `Waker.noop()`, burning 100% of one core (>1M polls per 500 ms wait
   on cross-thread wakes).
2. Without a reactor in `task::Context`, OS/timer leaves (`timer::Sleep`,
   `tcp::{TcpListener, TcpStream}.readable`, `udp::UdpSocket.readable`,
   `fs::watch::WatchNext`, `process::child::ChildExit`, `os::signal::SignalNext`)
   either blocked synchronously inside `poll()` (`wait_forever` / `wait` / `next(null)`)
   or parked indefinitely without registering a wake source.

## Solution

1. **Generation-stamped static parker table (`stdlib/std/task.agni`):**
   - `PARK_SLOTS` holds 128 static `ParkSlot` entries (`Atomic<u32>` packing
     `(generation << 2) | (active << 1) | notified` plus 16 inline lock-free
     `ParkTimerSlot` entries).
   - `block_on` allocates zero heap memory per call and never points `Waker` or
     timer `Registration` values at stack frames. Stale `Waker.wake()` or
     out-of-order `Registration` drops after `block_on` returns check the active
     bit + monotonic generation atomically and become safe no-ops.
   - Before each `op.poll(&mut cx)`, `block_on` clears the `notified` bit with
     `seq_cst` ordering. When `op.poll` returns `.pending`, `block_on` sleeps via
     OS futex (`sys::futex_wait` — `WaitOnAddress` on Windows, `FUTEX_WAIT_PRIVATE`
     on Linux, `__ulock_wait` on macOS) bounded by the earliest active timer
     registered on `Context.register_timer`, avoiding lost wakeups.
2. **Explicit spin and custom park executors (`stdlib/std/task.agni`):**
   - `pub fn block_on_spin<ref O: Operation>(var op: O): O.Output` preserves
     explicit busy-polling with `Waker.noop()` (zero futex / OS calls).
   - `pub interface Park` + `pub fn block_on_with<ref P: Park, ref O: Operation>(parker: &mut P, var op: O): O.Output`
     drives arbitrary embedded (`WFI` / interrupt) or custom parkers.
   - Freestanding targets use `@target::family("freestanding")` no-op futex stubs
     so `std::task` links cleanly when OS threads / reactor are absent.
3. **Timer hook vs non-blocking leaf `io::ErrorKind.unsupported`:**
   - `io::ErrorKind` (`stdlib/std/io/error.agni`) adds `unsupported`.
   - `Context.register_timer` delegates either to `Reactor.register_timer` (under
     `OsReactor`) or to `block_on`'s `BlockTimer` (leaving `Context.has_reactor()`
     `false` so I/O leaves still see no OS I/O reactor).
   - Leaves (`timer::Sleep`, `net::tcp`, `net::udp`, `fs::watch`, `os::signal`,
     `process::child`) return `.unsupported` immediately instead of synchronously
     blocking inside `poll()` when `Context.register*` returns `null`.

## Verification

- `tests/test_l10_2_block_on.py` (4/4 tests pass):
  1. 500 ms `p11` cross-thread wake wait measured `POLLS=2` (`<= 3`), `WALL_MS=500`, waiting-thread `CPU_MS=0`; 200 ms `timer::sleep` under `block_on` measured `SLEEP_WALL_MS=202`, `SLEEP_CPU_MS=0`.
  2. Wake after parking, pre-park notification, and stale wake across 150 `ParkSlot` reuses.
  3. Explicit `block_on_spin`, custom `Park` + `block_on_with`, and immediate `io::ErrorKind.unsupported` across no-reactor `timer::sleep`, `TcpListener.readable`, `UdpSocket.readable`, `Watcher.changed`, `SignalListener.next`, and `Child.exited`.
  4. Freestanding / minimal IR linkage (`block_on_spin` omits `OsReactor`, `std::thread`, `WaitOnAddress`, `WakeByAddressSingle`).
- `ctest --test-dir build-release -R "doc-examples-std|std-index|capability-graph"` (3/3 passed).
- `cruxc check -j 1` passed across all 11 touched stdlib modules on both `windows-x64` and `linux-x64`.
- Deferred (`DEBT`): ASan/TSan multi-thread stress run and `packages/rhift/src/async_wait.agni` (`FenceWait`) migration deferred to Hardening and Package Migration phases.
