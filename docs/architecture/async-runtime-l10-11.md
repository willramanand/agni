# L10.11b–d Design Note: Blocking Pool, Channels, Notify, Jobs-as-Op, and Budgeted Executor

> Status — implemented. Reviewed at `faa96a1ef`.

Tracks: [language-simplification-roadmap.md](language-simplification-roadmap.md) (`L10.11b–d`), [language-simplification-design.md](language-simplification-design.md) (`D6.10`), [async.md](async.md) (`D1145`), [04-async-concurrency.md](lang-review/04-async-concurrency.md) (`§C10`).

---

## 1. Deliverables

1. **L10.11b — `std::task::blocking::Pool` & Async DNS (`stdlib/std/task/blocking.agni`, `stdlib/std/net/async_tcp.agni`)**
   - **Problem:** `AsyncConnectHostOp.poll` (`stdlib/std/net/async_tcp.agni:793`) previously called blocking `tcp::resolve_host` (`getaddrinfo` / `GetAddrInfoW`) directly inside `poll`, stalling the executor thread.
   - **Design (`D1145`):** `std::task::blocking::Pool` provides an explicit elastic thread pool (`Pool.new(max_threads)` / `Pool.with_defaults()`). Worker threads spawn lazily on demand up to `max_threads` (zero threads allocated unless `run` is called) and drain/join deterministically on `Pool` drop. `Pool.run(f)` type-erases `F: FnOnce(): T + Transfer` cleanly into a `BlockingOp<T> impl task::Operation`, sharing an atomic ref-counted `Packet<T>` protected by `Mutex` so dropping `BlockingOp` mid-flight abandons cleanly without leaks or UAF.
   - **Async DNS:** `AsyncConnectHostOp` offloads `tcp::resolve_host` onto a lazily-initialized DNS `blocking::Pool` (`connect_host`) or caller-supplied `&blocking::Pool` (`connect_host_on`) via `BlockingOp<DnsOutcome>`, checking `Context.reason()` before, during, and after DNS completion.

2. **L10.11c — Async Channel, `Notify`, and `jobs::Handle` as `Operation`**
   - **`std::task::channel` (`stdlib/std/task/channel.agni`):** Bounded MPSC (`bounded`/`channel(cap)`) and unbounded (`unbounded()`) channels sharing `AtomicShared<Mutex<ChannelState<T>>>` and mirroring `std::sync::mpsc` error types (`SendError<T>`, `TrySendError<T>`, `TryRecvError`). `SendOp<T>` and `RecvOp<T>` implement `task::Operation`; wakers are swapped out (`null`) under lock and woken **outside** the mutex so receivers/senders wake at most once per state transition with zero deadlock or double-wake.
   - **`std::task::notify::Notify` (`stdlib/std/task/notify.agni`):** Permit-based (`stored_permits <= 1` for `notify_one`) + broadcast (`notify_all`) async notification over `AtomicShared<Mutex<NotifyState>>`. `Notified` removes unconsumed waiters on drop and forwards any unconsumed permit to the next waiter.
   - **`std::jobs::Handle<linear R> impl task::Operation` (`stdlib/std/jobs.agni`):** Added `waker: Mutex<task::Waker?>` to `Packet<R>`. `finish` sets `done = 1` (release) before taking and waking any registered `Waker` outside the lock; `Handle.poll` double-checks `done` under the same lock to prevent lost wakes. Note `std::task` never imports `std::jobs` or `blocking`, keeping `std::task` freestanding.

3. **L10.11d — Bounded Executor Budgets (`stdlib/std/task/local.agni`)**
   - Added `LocalExecutor.run_for(budget: Duration): usize` and `LocalExecutor.run_polls(max_polls: usize): usize` (plus `run_for_with(budget, reactor)`), backed by a shared round-robin `poll_budgeted` helper using an internal `cursor` index so partial passes never starve tail slots. Loops terminate immediately on stall (`0` polls in a full scan), `max_polls` reached, or `Instant.now() >= deadline`.

4. **Freestanding & Module Hygiene (`test_l5_1a_import_hygiene.py`, `tests/test_l10_11_runtime.py`)**
   - Every new module imports leaves directly (`std::sync::mutex`, `std::sync::arc`, `std::collection::deque`, `std::task::waker`, etc.) with zero facade imports inside `std`.
   - `std::task` (`stdlib/std/task.agni`) and `std::task::local` (`stdlib/std/task/local.agni`) introduce zero dependencies on `OsReactor`, `std::thread`, `std::jobs`, or `std::task::blocking`, preserving freestanding LLVM-IR linkage without threads or reactor symbols.
