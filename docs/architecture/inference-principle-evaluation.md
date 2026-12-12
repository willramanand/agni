# Where a move can be inferred

> Status — historical. Reviewed at `89336185a`.

This review applies [the proposed principle and criteria](language-simplification-design.md#0-principles)
to two ownership decisions for L6.7 and LD-007. It leaves the specification unchanged.
Keep [LD-031 as revised](language-decision-ledger.md#additional-user-decisions-on-2026-12-12).
Reject general last-use moves as recommended in [LD-020](language-decision-ledger.md#alternatives-the-review-recommends-rejecting).
The performance evidence needed for F4 remains open.

## What the reader sees

Suppose `item` owns a noncopyable value and both `pass` and `consume` take it by value.

| Expression | Return rule | General last-use proposal |
|---|---|---|
| `return item;` | Transfers the value if a move is legal | Also transfers it |
| `return move item;` | Same transfer | The explicit transfer still works |
| `return pass(item);` | E0205. Write `return pass(move item);` | Could consume the argument silently on its last use |
| `consume(item);` followed by a later read of `item` | The call already requires `move` | Adding the read can make the earlier implicit move invalid |

The by-value parameter always consumes the argument. A later read cannot turn
that parameter into a borrow. What changes under last-use inference is whether
the compiler accepts the omission. Branches, loops and deferred reads would
all enter that decision.

The [return rule](return-moves.md) follows the value delivered to the caller.
It includes expression bodies, owned fields of a by-value receiver, selected
branches and built-in `ok` and `err` payloads. It stops at ordinary arguments,
even for a user function named `ok`. A library identity function would itself
have a consuming parameter. Keeping every move explicit would preserve the
previous rule but leave both the extra keyword and the difference between
returning a fresh owner and a named one.

## F1 and the non-negotiable rules

| Checks | Return rule | General last use |
|---|---|---|
| N1–3, N5–6 | The existing move needs no collector, reference counting, heap allocation, synchronization or async runtime. | Reusing that move would need none of these either. |
| N4 | The result position signals transfer. The caller receives the owner. Copyable values still copy. | Fails. Silent transfer at ordinary calls hides where responsibility for cleanup changes. |
| N7–10 | No preprocessing, new implicit conversions, inheritance or exceptions. | These mechanisms are unnecessary here too. |
| N11–12 | The same loan, partial move, destructor and linear checks apply. Debug and release tests check drop order and single evaluation. | Last use alone proves neither legal extraction nor absence of live loans. Equivalent checks would still be required in all builds. |
| N13–14 | The checker uses the typed body and declared contracts. C ABI and freestanding requirements stay unchanged. | Local control-flow analysis could suffice without changing ABI or runtime dependencies. |
| N15 | Incremental cost needs measurement. | Added analysis would need measurement and justification. |

N4 needs a precise reading. If every transfer requires the literal token
`move`, LD-031 conflicts with it. Return position supplies the visible
transfer context. Apply “one spelling” here as a preference. For a legal
transfer, `return item;` is the canonical form and `return move item;`
remains valid. The proposed principle should state that distinction.

## F2–F8 and publication

| Criterion | Return rule | General last use |
|---|---|---|
| F2 Simplification | The [audit](language-simplicity-audit.md#reproduction-checks) found 2,302 direct and 808 `ok` candidates across six trees. Each eligible site saves one keyword. | Total `move` counts do not tell us which ordinary calls are legal last uses. Net savings are unknown. |
| F3 Local reasoning | A reader can identify the result and consult its type and ownership. | Body-local analysis is plausible, but a reader must also examine later paths to see whether an omitted move is allowed. |
| F4 Build cost | No isolated before-and-after timing here. | No implementation or timings. |
| F5 Diagnostics | Existing codes cover invalid moves. The editor offers an explicit move for eligible E0205 arguments. | Would need to explain the consuming use and the later use that prevents inference. No such evidence here. |
| F6 Migration | [Optional rewrite](../migration/language.md#l-dx2--optional-moves-at-return). Existing explicit moves remain valid. | A compatible extension could keep explicit moves. A mechanical removal would require flow information. |
| F7 Implementation | One C++ checker normalizes both forms to the same move. No extra dispatch or specialization is required. | Could reuse lowering, but would require a decision about moves across control flow before validating them. |
| F8 Demand | The s02 field and s05 generic return cases exercise the audited friction. | Those examples need only the return rule. They give no independent reason to relax ordinary calls. |

The 2026-12-11 audit counted textual candidates at `16a3fbaf5`. Its sentence
requiring explicit field moves predates the 2026-12-12 revision of LD-031.

Under [D3.1](language-simplification-design.md#d31-rule), a caller learns
ownership from the signature and published type facts. Which local supplied
the result stays inside the body. A closure consuming an owned capture can
become `FnOnce`. A user of that closure needs its callable contract. If that
fact crosses a unit boundary it must participate in the interface fingerprint.
Neither proposal justifies reading another unit's body or invalidating
callers merely because the author wrote `move`.

## Evidence still needed

The [compiler tests](../../tests/test_compiler.py) named `test_return_moves_*`
cover cleanup, closures, coercions, generic instances and invalid extractions.
The [editor tests](../../tests/test_lsp.py) include `test_implicit_move_return_diagnostics`
and `test_code_action_insert_explicit_move`. These checks do not measure build cost.

For F4, isolate the return change on identical input using the
[L4.1 harness](compiler-work-counts.md). Match tools, cache state and host
load. Compare edit time against the [roadmap](language-simplification-roadmap.md)
default of 1% and report generic instances and borrow work separately.
Apply the 5% budget to a borrow-heavy workload under F4.
Compare clean and warm callers after toggling a redundant `move`. Check
diagnostics and interface reuse, including a closure case. A timing for an
unrelated ownership change cannot establish this result.
