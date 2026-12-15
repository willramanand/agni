# Shared reborrows in loops

> Status — implemented. Reviewed at `89336185a`.
> This describes the regression cases and their measured outcomes.

The L3.3 fast target covers two generated programs that the reference model
accepts. Each repeats `r = &*r` on a shared reference in a loop. The checker
now accepts both.

## Identifying the programs

The Agni packages roadmap at `c46ddf23` recorded two conservative E0902
results on the fast tier on December 11, 2026. Cairn main then pointed
to `16a3fbaf5`. The exact compiler used by the roadmap author was not
recorded. The retained Windows Release run that evening after frontend
retirement and the later `cfa524890` run both recorded just these two
disagreements among seeds 0 through 299. The saved Windows sources were
byte-identical between runs. The [generator](../../tests/borrow_model/gen.py)
and [model](../../tests/borrow_model/model.py) were unchanged from
`16a3fbaf5` through `9763f9352`. Replaying both originals on `9763f9352`
gave the same E0902 results.

| Source (LF in Git) | Original Windows SHA-256 (CRLF) | Model | Before | After |
| --- | --- | --- | --- | --- |
| [227](lang-review/borrow-model/s227.agni) | `7962622ca336111ffce7cba07cccc8ce0e460fb497efddf5b84d54dca6e93755` | Accept | E0902 at 38:18 | Accept |
| [291](lang-review/borrow-model/s291.agni) | `d4069c155acdf4687870720e565bba4490a412e6fce3ad9783bf8a205cfbc8d6` | Accept | E0902 at 26:18 | Accept |

## Why sharing the loan is safe

The checker assigns a loan ID to each borrow expression, place and
mutability. On the next iteration the incoming reference may already
permit the same ID. For a shared `&*r` of a shared reference to a value
that carries no borrows, this is another read of the same place. The ID
already belongs to the incoming set, so inserting it grants no additional
access. The checker still tests for conflicting loans and retains all
ancestor permissions. Copies keep the loan live until their last use.

The exception excludes exclusive reborrows, raw pointers and referents
carrying other loans. The separate conflict check for a previous iteration's
live exclusive loan stays in force. The dense and sparse regression tests
cover nested loops, branches, copies, writes to a parent or a field, a move
of the owner, escaping storage and the source contract of a returned borrow.

## Model results

The Windows Release runs at `e99359f8d` and `cfa524890` saved the same 46
disagreements. Checking those sources on `9763f9352` reproduced all 24 E0902
results and 22 other rejections. The Windows Debug build with the shared
reborrow change then ran both complete tiers. Each tier began at seed 0.

| Tier and run | Both accept | Both reject | Model accepts, E0902 | Model accepts, other rejection | Unsound acceptances |
| --- | ---: | ---: | ---: | ---: | ---: |
| Fast before | 75 | 223 | 2 | 0 | 0 |
| Fast after | 77 | 223 | 0 | 0 | 0 |
| Slow before | 5,036 | 14,918 | 24 | 22 | 0 |
| Slow after | 5,055 | 14,918 | 4 | 23 | 0 |

All 27 remaining disagreements matched previously rejected sources by
SHA-256. The checker now accepts 19 more valid programs. Four still need a distinct
identity for a mutable reborrow (11737, 11811, 17996 and 19521).
Seed 7864 now reaches a second loop where `r5 = &v10` assigns a reference
to an iteration-local variable into an outer binding. The storage rule
rejects this at line 44 with E0204 even though the model accepts the
program. The earlier E0902 at line 21 hid that restriction. This remains
a disagreement. No program exhausted the model budget or produced an
invalid result.

The old [ceilings](../../tests/borrow_model/baseline.json) allowed three
imprecise fast results, 51 imprecise slow results and 50 other slow
rejections. The new limits match the observed counts. This keeps a future
regression from consuming the unused allowance. The fast limit for other
rejections stays at zero.

## Reproduction

Run [test_borrow_model.py](../../tests/test_borrow_model.py) with the
compiler path, a fresh work directory and `--tier fast` or `--tier slow`.
The harness saves disagreements and deletes generated matches. Use
`--start 227 --seeds 1 --no-baseline` or substitute 291 to isolate either
case. Run [borrow_diff.py](../../tests/borrow_diff.py) with `--oracle`, the
compiler path, `--work` and a fresh directory for each tier. It forces the
dense and sparse engines separately, including on small bodies.
