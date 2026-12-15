# Where a move can be inferred

> Status — historical. Reviewed at `cc33476b4`.

This review applies [the proposed principle and criteria](language-simplification-design.md#0-principles)
to two ownership decisions for L6.7 and LD-007. It leaves the specification unchanged.
Keep [LD-031 as revised](language-decision-ledger.md#additional-user-decisions-on-2026-12-12).
Reject general last-use moves as recommended in [LD-020](language-decision-ledger.md#alternatives-the-review-recommends-rejecting).
F4 remains open. The [Windows trial](#f4-measurements-on-windows)
could not establish whether edit time stayed within the 1% budget.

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
| F4 Build cost | Equal measured borrow work and instance counts. The borrow check stayed within budget. The edit trial was inconclusive. | No implementation or timings. |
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

## Correctness checks

The [compiler tests](../../tests/test_compiler.py) named `test_return_moves_*`
cover cleanup, closures, coercions, generic instances and invalid extractions.
The [editor tests](../../tests/test_lsp.py) include `test_implicit_move_return_diagnostics`
and `test_code_action_insert_explicit_move`. These checks do not measure build cost.

## F4 measurements on Windows

On 2026-12-12 both compilers did the same measured work. The edit trial
could not resolve the [roadmap](language-simplification-roadmap.md) budget
of 1%. The observed spread crossed that threshold on both edits and other
builds ran during the test. The borrow-heavy check stayed within its 5%
budget on this host.

For each pair, divide the candidate time by the baseline time and subtract
one. The table gives the median change and the third and tenth smallest
wall-time changes among the 12 pairs. This range shows the observed spread.
The two columns of milliseconds are separate medians, so their ratio can
differ from the paired result.

| Workload | Baseline ms | Candidate ms | Paired wall | Wall spread | Paired CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| One body | 3468.42 | 3444.94 | +0.19% | −1.68% to +1.24% | −0.31% |
| New instance | 3449.55 | 3465.48 | −0.03% | −1.08% to +1.70% | +0.41% |
| Borrow check | 1483.35 | 1474.92 | −0.72% | −2.47% to +0.84% | −0.77% |

The harness flagged the last one-body pair on both sides. The CPU reading
after that pair was 32%, above the 25% contention threshold. The harness
flagged no new-instance pair. An independent watcher sampling every 800 ms
saw compiler processes outside the two builds on nine readings during the
new-instance run. Twelve other readings during the edit trials lacked a
compiler path. A future test needs a quiet host and enough pairs to resolve
the 1% limit.

The borrow check ran first. The wait before warm-up reached 90 seconds
with an outside compiler still present. Before measuring, the harness
waited another 60 seconds and found no competing build. All 12 measured
pairs and the final load check were clear. Sampling can miss brief overlap.

### All wall times

Each cell shows baseline / candidate milliseconds in sample order. The
summary includes every pair, including the flagged one.

| Pair | One body | New instance | Borrow check |
| ---: | ---: | ---: | ---: |
| 1 | 3549.68 / 3639.82 | 3569.96 / 3700.01 | 1457.25 / 1469.42 |
| 2 | 3722.86 / 3721.64 | 3383.66 / 3397.45 | 1453.98 / 1485.67 |
| 3 | 3435.47 / 3377.74 | 3477.60 / 3539.17 | 1499.30 / 1462.29 |
| 4 | 3419.55 / 3433.80 | 3402.26 / 3348.92 | 1511.75 / 1427.49 |
| 5 | 3462.25 / 3390.29 | 3410.63 / 3387.81 | 1474.53 / 1504.40 |
| 6 | 3474.58 / 3407.50 | 3453.68 / 3437.36 | 1475.39 / 1487.83 |
| 7 | 3441.70 / 3390.41 | 3445.42 / 3490.65 | 1484.28 / 1464.81 |
| 8 | 3424.61 / 3466.65 | 3643.43 / 3604.18 | 1502.33 / 1463.35 |
| 9 | 3496.45 / 3443.24 | 3509.27 / 3465.75 | 1536.15 / 1505.64 |
| 10 | 3551.67 / 3595.66 | 3496.07 / 3465.21 | 1511.54 / 1491.28 |
| 11 | 3415.53 / 3446.63 | 3367.20 / 3424.41 | 1482.42 / 1480.42 |
| 12 | 3494.83 / 3540.13 | 3428.70 / 3473.95 | 1450.90 / 1462.99 |

### Compiler work

A separate pass with counters ran under load. Only counts from that pass
are used. Both revisions predate the [new work counters](compiler-work-counts.md).
They report total generic instances. Neither provides a user and standard
library split.

| Build | Borrow work | Instances | Code generation units built / reused |
| --- | ---: | ---: | ---: |
| One body | 20,598,896 | 5,825 | 16 / 1,554 |
| New instance | 20,586,981 | 5,826 | 17 / 1,553 |
| Borrow check | 30,377,750 | No code generation | No code generation |

Both edits used a standard library snapshot. The new-instance edit added
one instance. Both restores returned to 5,825. The harness verified each
program's exit code against the generator after the edit and the restore.

### Reproduction

Build baseline `99daae13f` and candidate `343007053` in separate clean
archives as in the [L4.1 baseline](vortex-edit-baselines.md#reproduction).
The three commits between them add implicit return moves, capture
consumption and interface coercions. This run used Windows 11 x64,
an i9-13900K with 32 logical processors, Clang 23.1.1 and Ninja Release
builds of `crux` and `cruxc` with two build workers. The benchmark used the
default development profile with full debug information, daemon off and
private standard library caches. Both revisions received identical source
text. The generated project contained 772,801 lines across 1,500 modules
and 12 packages.

Use the harness from `e52dec6f8` for both compilers. Set `AGNI_DAEMON=off`
and `AGNI_STD_CACHE` to a fresh baseline directory.

```text
python -I scripts/benchmark_builds.py --shape vortex --command build
  --tools crux --opts O0 --debug full,full
  --crux <candidate> --baseline-crux <baseline>
  --crux-env AGNI_STD_CACHE=<fresh-candidate-directory>
  --work <fresh-work> --out <report.json> --keep-work
  --scenarios one-body,new-instance --samples 12 --seed 1 --order-seed 1760
  --check --wait-idle 12 --max-wait 90 --quiet-cpu 25 --timeout 300
```

Repeat in fresh directories with `--samples 1 --crux-counters` for counts.
The count pass omitted the idle wait. The harness shuffled each pair.
Each compiler ran first six times per workload.

For the borrow check, generate `load.agni` with the following Python code
and the same harness revision. Each of 2,048 functions returns a named
owner with the explicit spelling both revisions accept.

```python
from pathlib import Path
import sys
sys.path.insert(0, "tests")
import borrow_shapes

lines = ["module load; struct Item { n:i32; } fn main() {}"]
for i in range(1024):
    for name, body, args in (
        ("live", borrow_shapes.live_borrowers(48), "c:bool,"),
        ("chain", borrow_shapes.reborrows(48), ""),
    ):
        statements = body.split("{", 1)[1][:-1]
        lines.append(f"fn {name}{i}({args}p:own Item):own Item{{{statements} return move p;}}")
Path("load.agni").write_bytes(("\n".join(lines) + "\n").encode())
```

Set `AGNI_STD_CACHE=off`. Run `cruxc check load.agni --format json --borrow-work-scale 0`
with each compiler once for warm-up, then use the harness's `execute` and
`gate` helpers for 12 pairs in the same order as one-body. Start a fresh
Python `random.Random(1760)` and shuffle a new candidate-first list per
pair. For the separate count pass add `--timings <file>`. Check for zero
diagnostics and a successful exit.

## Reuse after changing the spelling

The two-module probe used this caller and a public function with a private
body. For the closure case replace `return move p;` with
`let f=fn [move p]():own Item{return move p;};return f();`.

```text
module app; import api; fn main():i32{let owner=api::get(42); return owner.n;}
```

```text
module api; pub struct Item{pub n:i32;} pub fn get(n:i32):own Item{let p=new Item{n:n};return move p;}
```

With the daemon and standard library cache off, use `cruxc build main.agni`
with `-o <output> --cache-root <directory> --format json --timings <file> --explain-cache`.
Build the explicit version, remove only the `move` after `return` and
rebuild. Restore the keyword and rebuild again. Keep the output path and
cache root fixed. Compare each spelling with a build in a fresh cache.

The baseline returned 42 for the explicit forms and reported E0205 for
each implicit form. On the candidate all clean and warm builds produced
no diagnostics and returned 42. In both cases the module fingerprints in
`metadata.json` stayed the same for the public interfaces. The caller's
object key stayed the same, the object was reused and the caller summary
hit on all four warm edits. Removing the keyword rebuilt the edited
module. Restoring it reused the original object. The closure still
prevented summary collection for its defining module.
