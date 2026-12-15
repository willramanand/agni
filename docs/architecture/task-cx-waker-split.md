# Phase 6 — L10.3: `task::Context` → `task::Cx` + `task::waker` Split

> Status — implemented. Reviewed at `ff9bca7e1`.

## Summary (D6.8, LD-015, D1126, D1131)

- **Rename (`std::task::Context` → `std::task::Cx`)**: Renames the async polling context from `std::task::Context` to `std::task::Cx` (rejecting `PollCx` per [LD-015](language-decision-ledger.md)), matching the ubiquitous `cx: &mut task::Cx` parameter and keeping cancellation/deadline `std::context::Context` unambiguous across the stdlib and user code.
- **Compiler lang-item binding (`src/lang_items.hpp`)**: Updates `LangItem::Context` path to `"std.task.Cx"`, matching `@runtime::lang_item("Cx")` on `pub ref struct Cx` in `stdlib/std/task.agni` so `async fn` lowering and `Operation.poll` checks bind to `std::task::Cx`.
- **Waker split (`stdlib/std/task/waker.agni`)**: Moves `Waker`, `WakerVtable`, `from_raw`, `noop`, `wake`, `clone`, `will_wake`, and `drop fn Waker` into `std::task::waker` (`module std::task::waker;`).
  - `std::task` re-exports both `pub import std::task::waker::Waker;` and `pub import std::task::waker::WakerVtable;` so callers importing `std::task` or `std::task::Waker` continue using the exact same nominal types.
  - `std::task::poll` and `std::context` depend directly on `std::task::waker` for waker types, breaking the waker-layer dependency on `std::task` (`task::Cx`) in preparation for moving `Done` in L10.7 (`std::context` stays completely distinct from `std::task::Cx`).

## Migrated Callers & Verification

- **Stdlib**: `stdlib/std/task.agni`, `stdlib/std/task/{waker,poll,reactor,local,timer}.agni`, `stdlib/std/context.agni`, `stdlib/std/fs/watch.agni`, `stdlib/std/net/{async_tcp,async_tls,tcp,udp,quic/endpoint}.agni`, `stdlib/std/os/signal.agni`, `stdlib/std/process/child.agni`, `stdlib/std/sql/{pool,async_sql,async_sql/{driver,mysql,pg,tds}}.agni`.
- **Docs & Examples**: `docs/manual/26-async.md`, `examples/async/frame_loop.agni`, regenerated `docs/std-index.md`.
- **Tests**: `tests/test_l10_3_task_cx.py` (waker delivery via `std::task::waker`, `task::Cx` polling, `std::context::Context` distinctness, and `windows-x64` / `linux-x64` stdlib checks) plus migrated `tests/test_l10_2_block_on.py`, `tests/test_l10_6a_combinators.py`, `tests/test_ld035_bufwriter.py`, `tests/test_l7_6_cleanup_and_hovers.py`, `tests/test_compiler.py`, `tests/debugger/async.agni`, `tests/fixtures/sql_*`, `tests/std_os/**`.
