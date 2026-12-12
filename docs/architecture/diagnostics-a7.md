# A7 diagnostic replay

> Status — implemented. Reviewed at `89336185a`.
> This describes the replay suite. The recorded failures are baseline results.

The [original audit](lang-review/07-concept-inventory-docs-diagnostics.md)
scored 16 programs at `16a3fbaf5`. This replay uses the same
[sources](../../tests/fixtures/diagnostics_a7) as the baseline at `75b0215f4`.
The current replay checks structured diagnostics for every error.
All 16 still fail. Both commands produce the same 17 errors. The second
program has two independent failures. Cases p15 and p16 belong to the
feature inventory.

## Evidence

A reviewer scores the attempted operation (A), why it fails (W), rule (R),
origin (O) and repair (F) from zero to two. Zero means absent or unusable,
one means partial and two means specific and useful. The primary span
helps identify the operation. Full origin credit requires a separate
location for the relevant declaration, loan or move. A useful explanation
can score well even when the compiler lacks structured facts.

The [L3.3 criteria](structured-diagnostics.md) require eight points per
diagnostic, an accurate kind and a nonempty fix for a mechanical repair.
The table records the kind observed in JSON 1.2. The
[expectations](../../tests/fixtures/diagnostics_a7/expected.json) specify the
required kind for each diagnostic. Only p02 and p14 have edits.
All 17 diagnostics meet the criteria.

| Case | Code | A | W | R | O | F | Total | Kind | Evidence and remaining work |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| p01 | E0202 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Names exclusive access to `w` and points to the loan. Copy the element before calling `grow`. |
| p02 | E0205 | 2 | 2 | 2 | 2 | 2 | 10 | proven | Identifies the discard and links `s` to its parameter. The reviewed move ends its lifetime here. The independent E0203 remains. |
| p02 | E0203 | 2 | 2 | 2 | 2 | 2 | 10 | conservative | Names `s`, locates the earlier move and suggests returning from the consuming branch. |
| p03 | E0204 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Identifies `other` and the default source `self`. Adding `from other` changes the method contract. |
| p04 | E0863 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Links the bound on `send` to `Cell.inner`. Suggests transferring data or keeping the owner local. The generic discard also needs a move. |
| p05 | E0213 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Links `&x` to the type parameter on `wrap`. Explains owned data and borrowing storage. Adding `<ref T>` alone exposes the restriction on `Box1`. |
| p06 | E0202 | 2 | 2 | 2 | 2 | 0 | 8 | proven | Links the imported whole-receiver contract and the loan. Both accesses happen in the same call. Copy the integer first. |
| p07 | E0207 | 2 | 2 | 2 | 1 | 2 | 9 | proven | Names `x` and suggests a move capture. The origin points to the closure rather than the binding. |
| p08 | E0863 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Links the bound on `thread::start`, the closure capturing `c` and `Cell.inner`. Leaves the choice of transferable data to the caller. |
| p09 | E0209 | 2 | 2 | 2 | 2 | 2 | 10 | conservative | Links `r` to the first await. Explains that the frame may move and suggests borrowing from a parameter. |
| p10 | E0208 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Links the early exit to the live binding `t` and names `Txn.commit`. The caller still needs the consuming receiver syntax. |
| p11 | E0302 | 2 | 2 | 2 | 2 | 1 | 9 | proven | Links the call failing with `ParseError` to the enclosing `IoError` contract. Suggests handling locally or reviewing a wrapping variant. |
| p12 | E0901 | 2 | 2 | 2 | 0 | 2 | 8 | unsupported | Points at `tasks`. Shows how to await one operation and explains that sequential awaits lose concurrency. |
| p13 | E0902 | 2 | 2 | 2 | 1 | 2 | 9 | conservative | Links `arr` to the initializer `[&v]`. Explains why the checker loses track of inner loans and shows a top-level binding. |
| p14 | E0100 | 2 | 2 | 2 | 1 | 2 | 9 | proven | Names the missing type and its module scope. The import passes a fresh check. The scope location cannot identify the intended declaration. |
| p17 | E0212 | 2 | 2 | 2 | 2 | 2 | 10 | proven | Links both directly returned inputs. Explains how `from a, b` affects the caller. Each single-source declaration still fails E0204. |
| p18 | E0901 | 2 | 2 | 2 | 0 | 2 | 8 | unsupported | Points at the module re-export. Shows how to re-export an item and use its unqualified name. |

## Checking the suggested changes

The p02 edit requires a decision about when to end ownership. A last use
alone cannot authorize a move. The runner checks the original hash, file,
offset, text and review requirement before applying the insertion to a
private copy. It verifies that E0203 remains until the consuming branch
returns early.

Only p14 has a single mechanical change in this review. The compiler
names the missing import, and inserting it leaves the rest of the program
intact. Other projects may define their own `ArrayList`, so the edit
requires review and the editor keeps workspace alternatives. The replay
checks the applicability, source hash and insertion, applies it to a
private copy and checks the result. The other
cases require choices about ownership, control flow, contracts or
unsupported behavior. A higher score for useful advice does not grant
permission to apply an edit.

I checked these alternatives on separate copies with the same compiler.
They illustrate the choices a caller can make. Some change behavior.

| Cases | Changes that passed `check` |
| --- | --- |
| p01, p06 | Copy the integer before taking exclusive access. In p06 pass a reference to the copy. |
| p02 | Write `discard move s` and return immediately from the consuming branch. Changing only the discard leaves E0203. |
| p03, p17 | Add `from other` to the method and `from a, b` to the function, respectively. |
| p04, p08 | Send an integer value instead of the cell. In p04 discard the generic parameter with an explicit move. In p08 return the integer directly. |
| p05 | Use `ref struct Box1<ref T>` and `wrap<ref T>` with a result from `v`. For an owned integer, pass `x` and return `b.v`. |
| p07 | Capture the integer with `new fn [move x]`. This changes how the closure acquires the value. |
| p09 | Move the local to the caller and pass a mutable reference into the async function. |
| p10 | Return `(move t).commit()` on both paths. This changes the early return value. |
| p11 | Add `parse wraps ParseError` to `IoError` and return `ok(v)`. The latter fixes a separate E0102. |
| p12 | Import `std::task`, create the operation normally and await it directly. This removes the requested parallelism. |
| p13 | Hold `&v` in a local binding. Use `byte_len()` on the view to fix the next E0102. |
| p14 | Import `std::collection::ArrayList`. |
| p18 | Re-export `lib::inner::one` and refer to `one()` directly. |

## Reproduction

Run `ctest --test-dir build -R '^diagnostics-a7$' --output-on-failure`
to check both commands, schema, classifications, spans, diagnostic order
and the existing explanations. New details can fill gaps. An incorrect
kind fails even on a previously unclassified row. After reviewing new
evidence, update the table and tighten the corresponding expectations.

Run `python -I tests/test_diagnostics_a7.py build/cruxc --require-complete`
with the local compiler path to list every outstanding criterion and fail
until all are met. On Windows use `build/cruxc.exe`. Scores come from this
review. The runner checks their arithmetic and matches each row to the
actual diagnostic. It does not infer quality from the presence of fields.
