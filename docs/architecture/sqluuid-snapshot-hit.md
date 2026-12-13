# L4.6: `sqluuid` Warm Stdlib Snapshot Hit

> Status — implemented. Reviewed at `9333f7212`.

## Diagnosis

In `docs/architecture/lang-review/05-stdlib-consistency-imports.md` (measured prior to v4 snapshot async support), `sqluuid` (`import std::sql::Uuid;`) warmed `std::uuid` (54 units) and missed on the remaining ~99 SQL/net/crypto/async units every build because `serialize_std_snapshot` refused stdlib modules containing `async fn` declarations (`std::sql::async_sql::*`, `std::net::async_tcp`, `std::net::async_tls`).

After v4 async operation persistence (`4a071d4a9`, `e866aef8b`) and follow-up fixes landed:
- `import std::sql::Uuid;` and `import std::sql;` (`152` `shipped_std` units + `1` root unit) pass `CRUX_INTERNAL_STD_SNAPSHOT_STRICT=1` cleanly with zero async wiring refusals, zero dropped operation types, and zero unwritable generic/tuple/closure instances.
- Cold builds publish all `152` `shipped_std` units; warm builds hit `std_snapshot_hit == 1` with `modules_checked == 1` and `std_bodies_checked == 0`.
- Sequential `std::uuid` -> `sqluuid` -> `sqluuid` builds hydrate the 53 `uuid` units on the first `sqluuid` pass, union-merge the remaining 99 SQL/net/crypto/async units into `std.cxmod`, and hit all 152 units on the next build.

## Hardening (`src/std_snapshot.cpp`)

During audit of `hydrate_std_snapshot_program` (`src/std_snapshot.cpp:5888-5895, 6307-6333`):
1. `implicit_import_modules` fixups now call `abort_all()` if a referenced `shipped_std` module fails to resolve in `live_by_mod`, instead of silently dropping `u.implicit_import_uses`.
2. `struct_interface_methods` hydration now calls `abort_all()` if the target `Structure` is absent from `program.structures` when all `req_modules` are live, refusing incomplete snapshots rather than dropping interface method bindings.

## Verification

- `tests/test_l4_6_sqluuid_snapshot.py`: verifies warm `std_snapshot_hit == 1` / `modules_checked == 1` / `std_bodies_checked == 0` under `CRUX_INTERNAL_STD_SNAPSHOT_STRICT=1` for `std::sql::Uuid` and `std::sql`, `uuid` -> `sqluuid` union-merge convergence, snapshot-on vs snapshot-off runtime + diagnostic parity, and refusal + self-healing on incomplete/corrupt `.cxmod` snapshots.
- `tests/test_compiler.py` (`test_async_generic_fn`): updated `Later.poll` to call `cx.waker().wake()` before returning `Poll.pending` so `std-snapshot-threads` passes completely under L10.2 parking `block_on`.
