# Structured diagnostics for the compiler and editor

> Status — proposed. Reviewed at `89336185a`.
> The implemented slices are identified below.

This is the proposed L3.3 design for [D7.2](language-simplification-design.md).
It preserves the verdict of each check. A reader should be able to tell what
they tried, which rule applies, where a restriction began and how to proceed.
An editor should still offer the same repair after a message is reworded.

The first slice implements the optional [1.2 report](../diagnostics-1.2.schema.json)
for `check` and `build`. It covers E0202 conflicts and E0902 provenance failures.
The [manual](../manual/13-diagnostics.md) describes version selection. The second slice adds a reviewed E0205 insertion for consuming arguments.
For a noncopyable local or direct field passed by value, the checker
reports the place and resolved parameter declaration even when no move
edit is safe (later use, live loan, repeating path, reference/owner/drop
parent, or `defer`), while omitting any declaration for indirect calls
and retaining all move-edit safety restrictions. The editor uses the
compiler's edit after checking it against the open document. Single-edit
lint fixes retain their existing format.

The third slice covers both E0203 move checks and the E0204 and E0207 failures
in the parser, checker and borrow analysis. Clients that advertise
`publishDiagnostics.relatedInformation` see additional origins such as the
parameter a returned borrow must come from. Existing related locations stay
visible for all clients. E0212 still handles ambiguous sources separately.

## Workspace actions

Some fixes need the editor's workspace index or a command such as rename.
The checker records a typed subject on the failing diagnostic. A local
duplicate (E0101) identifies the binding. An unknown module (E0110) gives
the path to search. A private item (E0111) gives its defining module, name
and declaration span, even when two declarations share a line. The editor
limits visibility changes to workspace files and open documents. It checks
the analyzed text against the current buffer before editing an open file.

A missing requirement (E0412) identifies the resolved interface and module,
the implementing type, and the member's name and kind. This lets the editor
find a signature through an import alias and use the type arguments written
at the conformance. The editor substitutes types in the original signature
once. Parameter names, source clauses and newly qualified paths retain
their bindings. If the caller cannot name an imported type, the editor
withholds the method stub. For an associated constant it checks alias
visibility and uses the resolved scalar type to choose a starting value.
A null initializer needs an explicit optional primitive type. For example,
if `Count` aliases `i32?`, the stub uses `i32? = null`. It preserves each
optional layer. Other scalar stubs retain the visible alias. The editor
withholds the constant stub when it cannot supply a valid initializer.
A stub can still need a method body or a different
associated type or constant. These subjects belong to the current analysis.
Neither JSON version exposes them or promises an automatic migration.

## Statement decisions

The checker distinguishes an ignored expression (`result.unhandled-statement`)
from a match (`result.unhandled-match`) and from other E0301 failures such
as an unused binding. It offers `try` when the enclosing function accepts
the error directly or through one `wraps` variant and the success value
can be ignored. It withholds `discard` for a value with a linear obligation.
Each 1.2 alternative carries the complete set of edits. A match may need
both a prefix and a final semicolon. For an unparenthesized binary
expression or cast, the checker groups the whole operand of `try`. For
example, `x ?? work();` becomes `try (x ?? work());`. The closing
parenthesis goes before any trailing comment. A `discard` statement
already consumes the entire expression.

For E0830 and E0601 the checker distinguishes `unsafe.missing-block` and
`unsafe.c-storage-access` from a forbidden pointer operator or a safe
reference to C storage. When the checker reaches the C name before the
enclosing borrow, it records `unsafe.c-storage-borrow`. Adding a block
would still leave a forbidden reference or view. The editor selects the
enclosing statement using its syntax tree and preserves the document's
line endings. It withholds a block that could hide a binding from later
uses. The 1.2 report describes the missing block and leaves the scope
decision to the author.

The editor offers these changes as quick fixes without `isPreferred`.
For each alternative it checks all ranges against the same source snapshot
before returning one versioned document edit. Clients without
`documentChanges` receive the same group in their `changes` map.

## Type mismatch decisions

For E0102, decide at the failed coercion or Result constructor, before the
checker loses the resolved types. Compare the actual payload types or enum
declarations for each arm independently. A contextual variant depends on
the arm. A qualified variant must name that arm's enum. Check literal
range before offering a narrower integer payload. Group both insertions
of a wrapper in one alternative. Neither arm takes priority. When the
original operand touches a keyword, the wrapper inserts one separating
space. For example, `return-1;` can become `return ok(-1);`. Existing
spaces and comments remain in place.

The checker reports `result.constructor` for a misplaced variant and
`type.mismatch` for failed coercion. It checks the variant's identity,
field names and visibility before considering its payload. For payloads
that have not yet been checked it uses literal values, in-scope bindings
and known function results. Floating destinations use the checker's
literal rounding and range checks, even for integer tokens. The checker
withholds a wrapper when the payload would require speculative type
checking. Wrapping an existing owner requires a place that can move
implicitly on return. A call that needs a separate move still requires
an explicit decision.

The checker limits numeric conversions to complete primary expressions.
A cast on an operand can change how the surrounding expression computes.
Reference fixes use the place and mutability facts from expression
checking. A shared temporary can serve a direct call whose result contains
no borrow. It cannot supply a retained reference. A returned borrow needs
a known input, including through a call that returns its argument's loan.
Dereferencing a borrowed value requires a copyable target. These are local
checks. A later return of a retained alias, a second mismatched operand
or an independent loan conflict can still prevent compilation after an edit.

All alternatives use the reviewed 1.2 path. The editor no longer
selects any code action by reading diagnostic text or splitting a
printed type. It still uses display names to write imports and signature
stubs. The compiler, project and live editor tests recheck each offered
alternative separately. The editor tests also check both position
encodings and enforce the absence of message predicates.

## Starting point

The [A7 replay](diagnostic-replay.md) tracks each original program through
both JSON 1.2 commands and separates regression checks from the remaining
acceptance criteria.

[A7 section 3](lang-review/07-concept-inventory-docs-diagnostics.md) scored
16 cases at `16a3fbaf5`. All 16 had empty `notes` and `fixes`. The report
counted 43 message and code matches in the editor. These are historical
measurements. The [registry changes](diagnostic-registry.md) have since
split several codes and removed internal names.

At `c582c6f74`, `Diagnostic` in `src/crux.hpp` already carries related
locations and one optional replacement. `Source::report` in `src/source.cpp`
writes empty notes but can emit that replacement as a hashed lint fix.
In `src/lsp/features_actions.cpp` a case-sensitive literal count finds nine
`message.find(`, five `message.starts_with(`, two `message == ` and one
`message.ends_with(` occurrences. Track these predicates separately from
code dispatch. A single action may use several of them.

## One record per reported occurrence

Extend `Diagnostic` with optional owned details. Leave successful paths free
of allocation for diagnostic facts. Construct details at the failing check,
while the checker still knows the place, operation and contributing sources.
Keep locations and printable user names alive across unit merges. Do not
retain AST pointers or borrow-engine indices. Preserve `sequence`, severity,
primary location, code and the existing order of diagnostics.

| Field | Meaning |
| --- | --- |
| `kind` | `proven` for a demonstrated violation of a rule or declared contract, `conservative` for insufficient proof, `unsupported` for an unavailable feature, `config` for a configuration error |
| `rule` | Stable dotted identifier for the check, such as `borrow.exclusive-while-shared`. Register the allowed identifiers and kinds against their diagnostic codes. Several rules can share a code. |
| `attempted` | Operation name and, when available, a source-level place. For example, a request for exclusive access to `items` during a call to `grow`. |
| `origin` | Ordered array of records with `role`, `span` and `message`. Roles include `loan`, `move`, `contract`, `capture`, `suspension` and `declaration`. Preserve distinct roles even at the same span. |
| `notes` | Explanations and legal alternatives that need judgment. Use an empty list when the diagnostic and fix already explain the next step. |
| `fixes` | Alternatives. Each has a title, applicability and one or more edits to apply together. A note can explain a repair even when there is no safe edit. |

Project the origins onto the existing `related` locations in the same order.
Preserve unrelated notes already attached by a caller and present each location
once per role. Use the existing user-facing name rendering for all strings,
including closure types and field paths. The checker supplies facts and a
shared formatter supplies the message. Renderers never classify English text.

## What the checker can establish

In `src/borrowing.cpp`, `conflict` already distinguishes a loan live on
every path from a possible conflict at a join. Preserve this distinction.
For an exclusive call with a known live shared loan, report E0202, `proven`,
the access and the loan site. Suggest ending the view before the call.
For a merged target with uncertain overlap, keep E0202 and the existing
“may conflict” qualification. Use `conservative` when the checker cannot
identify a conflicting path. Never turn possible overlap into a claim that
an execution modified the borrowed field.

For A7 p06, a method may require all of `self` even if its body touches
only one field. Point to the receiver contract and explain the conflict
with that contract. Do not claim to have observed a write. Offer a narrower
view only if the method analysis can establish it. E0902 describes a limit
of the proof itself. Name the missing fact and give a supported alternative,
such as keeping a reference in a top-level binding for a rejected nested
reference case. Verify the suggested form with the same compiler.

| Code | Rule examples and evidence to retain | Useful next step |
| --- | --- | --- |
| E0202 | Conflicting access, loan kind and site, relevant call, loop, destructor or deferred receiver. Distinguish the receiver from a shared field loan. | Move the mutation past the last use of the view where legal. |
| E0203 | Use after a move on some paths. Identify the binding, moving branch and later use. | Consume once after the join or return from the consuming branch. |
| E0204 | Escape, invalid source declaration or wrong returned input. Identify the loan and the declared or default source. | Return a value from an allowed input, or review the function's source contract. |
| E0205 | A consuming argument needs an explicit move. Identify the place and the by-value parameter when available. | Offer a reviewed insertion for an eligible local or direct field. Leave implicit returns alone. |
| E0207 | Disallowed borrowed storage, self-reference or a borrowing capture in a boxed closure. Identify the destination and capture or field. | Keep the view local, or offer an owned capture after checking move legality. |
| E0208 | Unconsumed linear value or absent cancellation rollback. Name the binding and exit, overwrite or suspension. | Identify a valid consuming operation or required rollback. Never invent cleanup. |
| E0209 | A frame borrow survives suspension. Link the binding and await in `src/async_transform.cpp`. Classify a possible frame move as conservative. | End the loan before suspension or borrow outside the frame. |
| E0302 | A `try` has no matching failure contract. Show the actual error type, enclosing result and relevant declaration. | Handle locally or review an explicit wrapping variant. |
| E0863 | Distinguish a failed Transfer or Share bound from an invalid assertion or missing invariant. Show the bound and failing field or capture. | Transfer an appropriate owner or correct the declaration. Never generate an unsafe assertion. |
| E0902 | Conservative ownership limit. Identify where the necessary source, alias or lifetime proof was lost. | Give a tested rewrite specific to that limit. Keep the analysis limit visible in the editor. |

Keep separate cases for E0212 (ambiguous return source), E0213 (borrowed
generic argument) and E0100 (missing name). The A7 p17, p05 and p14 examples
predate these distinctions. A rule must identify the failing check even when
the same code also serves unrelated errors.

## Wire format and presentation

The [1.0 and 1.1 schema](../diagnostics.schema.json) forbids extra properties.
Keep `--format json` at 1.1. Propose `--format json --diagnostics-version 1.2`
for check and build. Give 1.2 a separate schema and fixtures. Reject unknown
versions with a usage diagnostic and preserve JSON error output when JSON was
requested. Honor the selection for early failures, cached results, daemon
requests and project forwarding. Advertise support before clients request it.
Keep the existing project report envelope and its default schema version test.

Making 1.2 the default with a 1.1 switch would reach more tools immediately
but break strict consumers before they could request compatibility. Opt-in
delays adoption and costs a second schema, projection fixtures and a version
choice in each client. Use one writer with a version gate and keep both
projections under test. Revisit the default only with a migration entry.

Version 1.2 retains the 1.1 fields and adds `kind`, `rule`, `attempted` and
`origin` together on migrated records. Reject partial groups. Validate
required coverage by code and rule in tests. Unmigrated records omit the
group. The 1.1 projection drops the new group but retains the messages,
related spans, notes and compatible fixes. Reuse the existing span and
edit definitions. Preserve command status and exit codes, including the
existing `unsupported` status for E0902. Diagnostic kind describes an
occurrence independently of command status.

File and project commands accept `--diagnostic-style=plain` for compact
text with structured origins and advice. Rich output uses the same facts
with excerpts and suggests `agni explain CODE` in the footer. Short output prints
locations. For source spans without color, use `agni check --diagnostic-style=rich --color=never`.
See [Color and diagnostics](../manual/02-toolchain.md#color-and-diagnostics).

The editor qualifies conservative failures and explains unavailable features
even when the client cannot show related locations. A client that advertises
related locations also sees the additional origins and advice for other
migrated checks. Hover and the project tool share registry explanations
and chapter targets. The migration test compiles the failing and corrected
examples printed for E0202, E0901 and E0902.

## Applying a repair

Use the schema's `machine_applicable` and `requires_review` values. A repair
is mechanical only when the checker identifies a unique safe rewrite.
Changing an API contract, selecting among borrowed inputs, consuming an
owner or altering error handling usually requires review. For instance,
`from a` and `from b` are alternatives, never adjacent insertions. For
an ambiguous signature preserve comments before the body. Never synthesize
a source that the returned value cannot borrow from.

Use half-open byte ranges and `original_sha256` over the exact source bytes
analyzed. Capture the hash from the corresponding source snapshot on demand.
A later disk read cannot establish which bytes were checked. A missing
source, stale hash, invalid character boundary, overlap or conflicting
insertion invalidates the entire alternative. Do not apply fragments.
Sort edits deterministically and apply in descending byte order per file.
Preserve line endings. Keep the existing lint replacement available through
a single adapter while migrating producers.

In `src/lsp/diagnostics.cpp`, retain the imported-file anchor, related
locations and capability-gated manual links. Omit `codeDescription` when
support is absent. Do not require clients to echo diagnostic data. In `Server::code_actions`,
use the current analysis and intersect the request range with the diagnostic
in its own document. Never take edits from client-supplied diagnostic text.
Use `LineIndex` for negotiated UTF-8 or UTF-16 positions. Preserve open
document versions in `documentChanges` and the single-file `changes`
fallback. Initially offer only complete single-document fixes. Suppress
stale actions and reserve preferred status for a unique mechanical repair.
Delete each migrated text predicate, including its fallback, in that slice.
Workspace searches and rename commands remain editor services.

The existing project `fix` path in `src/project_main.cpp` runs lint, requires
success and reads every eligible edit. Preserve those defaults. L11.2 adds
a distinct `agni fix --migrate <id|all>` mode with a preview diff by default.
Use a reviewed mapping from [guide IDs](../migration/language.md) to rules
and fix alternatives. Allow an error repair only under its selected migration.
Require explicit machine applicability, validate the complete edit group and
project boundaries, then check the staged result before writing. Reject
ambiguous, overlapping or stale batches and point judgment calls to the guide.
Test a second pass that proposes no further changes.

## Delivery and acceptance

1. Freeze 1.1 and text fixtures. Add the owned facts, 1.2 writer and schema.
   Start with E0202 at `conflict` and an E0902 lost-provenance case. Cover
   certain and possible loans, deferred reads and an imported contract.
2. Move the existing E0205 explicit-move action into the compiler. Offer
   a reviewed insertion for an eligible consuming argument. Exclude static
   values, overlaps, dereferences and already moved places. Preserve legal
   implicit returns. Test the same action after changing the English message.
3. Cover all sites in the table, the split codes and the remaining A7 cases.
   Add per-code JSON goldens and LSP action tests. Exercise syntax-only
   failures, non-ASCII text, imported files, stale documents, conflicting
   edits, lint fixes, missing hashes and rechecked repairs. Compare direct,
   cached and daemon output. Test `check`, `build` and the project report.
4. Replay A7 p01–p14 and p17–p18. Preserve original sources and record
   any newly valid cases alongside a current failing variant. Score each
   diagnostic from zero to two for attempted operation, explanation, rule,
   origin and repair. Require at least eight of ten on each, accurate kind
   and nonempty fixes for mechanical repairs. Publish the per-case evidence.

Measure ownership precision independently of diagnostic wording. The
[shared reborrow results](borrow-loop-precision.md) identify the two fast
seeds, preserve their sources and report what happened to the other
disagreements. Keep both [model tiers](../../tests/borrow_model/baseline.json)
and require zero unsound acceptances. Only a valid program that now passes
counts as a precision improvement.

## Comparing reports across commands

Run `ctest --test-dir build -R '^diagnostics-parity$' --output-on-failure`
for a small check. It covers the imported receiver contract in A7 p06,
a match with two alternative pairs of edits, a mechanical lint repair
and an edit to an imported file. The [runner](../../tests/test_diagnostic_parity.py)
also has a longer phase exit check. Pass the same `agni` path to both runners.
On Windows use `build/agni.exe`.

```text
python -I tests/test_diagnostic_parity.py --inventory
python -I tests/test_diagnostic_parity.py build/agni --full
python -I tests/test_diagnostics_a7.py build/agni --require-complete
```

The full comparison uses all 16 original A7 sources and additional cases
for the parser, checker, borrow analysis and suspension checks. For each
command and report version, it compares the complete parsed compiler report
from a direct invocation against two invocations with a private cache,
a resident compiler and the nested report from an offline project with and
without the daemon. All read the same files. It compares diagnostic arrays
between `check` and `build`. Lint runs on `check` only. The runner changes
an origin role and a replacement in separate copies to test the comparison.

Each run uses a unique daemon ID and checks the number of requests served.
A successful build must record a cache miss followed by a hit. Changing
only an imported file must then expose the error at its actual source.
Restoring the file must clear it. A repeated failing command alone gives
no evidence of a hit. The runner checks the hashes and byte boundaries of
reviewed edits, applies each complete choice to a separate revision and
checks it again. Ordinary `fix` must refuse the import, consuming argument,
statement and type mismatch decisions. For the lint warning, preview leaves
the source alone and applying the fix must produce the compiler's proposed
bytes.

The inventory lists examples by rule and direct references in producer
files. A `GAP` identifies a rule without an example in this comparison.
One example cannot establish coverage of every producer of a rule. The
separate [editor tests](../../tests/test_lsp.py) check unsaved documents,
stale requests, client diagnostic text and UTF-8 and UTF-16 ranges. Keep
those tests and the strict A7 score check alongside the command comparison.

Use `--code E0202 --code E0207` instead of `--full` to select codes. The
[additional programs](../../tests/diagnostic_parity_cases.py) each include
a change that must pass a fresh check and a resident check. The inventory
counts the ten codes in the acceptance table separately from the split
codes and the extra statement, type mismatch and unsafe checks. A change
to the set of uncovered table or split rules fails the full comparison.
Review the inventory and the earlier rejections when adding a rule or
making a new source case possible.

On Windows Release, the first comparison at `a45eba9c5` covered 36 named
rules and the strict A7 replay passed all 17 diagnostics. Against the
compiler sources at `be9f323e6`, the expanded comparison passed 62 cases
and the dependency edit. The daemon served 537 requests. The examples
covered 44 of 98 rules in the table, all ten split rules and all five
additional rules.

With the same compiler, `--code E0204` passed 36 cases and the dependency
edit with 333 resident requests. These cover all 36 named E0204 rules,
including destinations behind a reference, returned sources, closures
and scoped tasks. A conservative result such as `borrow.store-argument`
still has command status `error`.

On that revision, `--code E0902` passed 21 cases and the dependency edit
with 201 resident requests. The added examples check primary tokens,
origin roles and source tokens independently of the command comparison.

At `bd7ca773f`, the Windows Release run passed all 115 cases and the
dependency edit. The daemon served 1,018 requests. The strict A7 replay
again passed all 17 diagnostics. E0102 covered a borrow, a conversion
and both result constructors after a `return` with no intervening space.
The examples covered 111 distinct rules out of 115. This includes 94 of
98 table rules, all ten split rules and all seven other rules. The runner
checks these four earlier rejections separately with accepted controls.

- For E0202, `&mut *x` on an input `x:&i32` fails the mutable place check
  with E0104. Changing it to `&*x` passes. This leaves
  `borrow.exclusive-from-shared` in `src/borrowing.cpp` untested.
- For E0207, `c ref struct` fails in the parser with E0901. The `ref struct`
  version passes. The parser selects C layout and reference storage from
  mutually exclusive declaration prefixes. This leaves the defensive
  `storage.borrowed-layout` branch in `src/checker.cpp` without a source
  example.
- For E0902, the only call to `move_restore` in `src/borrowing.cpp`
  already checks that the place matches the store target. Naming the root
  twice in the right operand fails with E0201 on the first move. It does
  not reach the `borrow.move-restore` check for a second move.
- For E0902, `borrow.place-origin` is the fallback in `place_paths`.
  Borrowing `&(x+1)` creates a temporary with a tracked place. Retaining it
  fails with E0204, `borrow.temporary-receiver`. We have no example that
  passes a place of an unrecognized kind to the borrow analysis.

Audit of those four earlier-rejected paths confirms each is defensive behind
earlier checks: `checker.cpp` enforces `mutable_place` (E0104) before
`borrow()`, `parser.cpp` selects `c_layout` and `ref_struct` in mutually
exclusive branches, `move_field` and `restorable_value` enforce store-target
matching and single-use E0201 before `move_restore` can see `restore_moved`,
and `checker.cpp` builds only tracked place expressions (`Name`, `Member`,
`Dereference`, `Index`, `Temporary`) before borrow analysis. Auditing all 13
multi-producer rules also confirmed consistent facts across sites after
retaining the destination `loan` origin in `same_loan_store` (`src/borrowing.cpp`)
when `!carried`.
