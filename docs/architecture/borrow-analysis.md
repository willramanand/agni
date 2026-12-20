# Borrow analysis and pass boundaries

> Status — implemented. Reviewed at `f0b9e1193`.

The checker and borrowing share the frontend library. Borrowing consumes
resolved types and checked bodies. The checker and code generation both
schedule borrow checks. A separate static library would put dependencies
in both directions until a coordinator owns that scheduling.

## Following a check

Start at [the borrow pass](../../src/analysis/borrow_pass.cc). It selects units,
applies summary bits when permitted, infers receiver views and runs [the body engine](../../src/borrow/run.cc). The coordinator supplies the current worker’s counter to each replay. The engine has no dependency on driver accounting.
The parallel pass collects results in unit order. On worker failure it restores
diagnostics, warnings and taint marks before the serial retry. Retain that
order even when a work queue visits the most expensive units first.

- [cfg.h](../../src/borrow/cfg.h) and [ssa.h](../../src/borrow/ssa.h) describe
  checked statements, control flow and liveness. Pinning also reads the CFG.
- [places.h](../../src/borrow/places.h) describes paths and their overlap.
  [place_index.h](../../src/borrow/place_index.h) owns the per-body index and
  interned sets. [undo.h](../../src/borrow/undo.h) rolls back speculative fills.
- [view.h](../../src/borrow/view.h) owns the dense state interface.
  [flow_state.h](../../src/borrow/flow_state.h) supplies storage and joins.
  [sparse.h](../../src/borrow/sparse.h) tracks loan regions.
- [replay.cc](../../src/borrow/replay.cc) handles dense replay of sparse
  decisions. Keep charge points in [work.h](../../src/borrow/work.h) stable.
  A changed first error or budget refusal is observable even when the
  eventual verdict agrees.
- Editors consume [facts.h](../../src/borrow/facts.h). The driver reads
  [pinning.h](../../src/borrow/pinning.h) for the subsequent pinning pass.

## Retiring the remaining dependencies

Each item corresponds to a temporary edge in
[compiler_layers.toml](../../scripts/compiler_layers.toml).

| Owner | Change | Evidence needed before removal |
| --- | --- | --- |
| Borrow engine options | Supply engine settings at the analysis boundary. Preserve per-input fuzz overrides and the current sampling of environment switches. | Dense and sparse selection, cutoff and cross-check controls agree. |
| Borrow coordinator | Replace direct progress calls with an observer. | Serial retry resets progress once and reports each visited unit. |
| Analysis session | Provide reusable summary facts and receive taint and observation updates. | Full, root-only and selected-unit checks agree on replay and diagnostic order. |
| Work accounting | Supply per-unit counters from the coordinator. | Shipped and user counts, saturation and budget failures match in serial and parallel runs. |
| Pass scheduling | Move calls from the checker and specialization workers to a coordinator after type checking. | Compare ordinary and generic bodies, partial failures and cancellation before separating targets. |

## Regression checks

Run the `borrow-contracts` and `borrow-regions` CTests first. The
[harness](../../tests/test_borrow_harness.py) checks access to state, exported
facts, work accounting and replay. Compare a candidate against a reference
with [borrow_diff.py](../../tests/borrow_diff.py) under identical engine
settings. Run its `--oracle` mode separately to compare engines, which can
legitimately spend different amounts of work. The
[borrow model](../../tests/test_borrow_model.py) provides independent expected
verdicts and requires the compiler's standard library.
