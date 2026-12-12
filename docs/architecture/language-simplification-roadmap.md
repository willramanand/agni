# Clynx language simplification roadmap

> Status — accepted. Reviewed at `89336185a`.
> Each row records its own progress.

Plan of 2026-12-11, updated on 2026-12-12. It combines the L section of `clynx-packages/ROADMAP.md` with tasks proposed
by the eight investigator notes (A1–A8 = `lang-review/01..08-*.md`). The lead copies accepted rows into the master
roadmap; this file is the detailed task source. Design: [language-simplification-design.md](language-simplification-design.md)
(D-refs), [structural-capabilities.md](structural-capabilities.md) (SC-refs). Choices: [matrix](language-decision-matrix.md),
[ledger](language-decision-ledger.md). Audit: [language-simplicity-audit.md](language-simplicity-audit.md).

For phase goals, a test plan, the decision map and the evidence to pass on, start with
the [language handoff](language-handoff.md). Row IDs match the L checkboxes in the
[ecosystem roadmap](https://github.com/willramanand/clynx-packages/blob/master/ROADMAP.md).
Keep the gate in each row when recording a result.

## 1. Rules for every row

Each row below inherits these requirements; a row's own cells add to them.

| Requirement | Content |
|---|---|
| Approval | The dated ledger defines approved scope. LD-030 through LD-041 have approved directions. A prototype or measurement decision leaves final semantics and specification edits unapproved |
| Design note | multi-file rows get `docs/architecture/<feature>.md` (problem, approach, file map, verification) before code |
| Regression test | each fix ships a test shown failing on the old compiler |
| Compatibility | For a breaking language change, start L11.1 with that change even during phase 0. Require a migration guide entry (L11.1) + fix-it if mechanical (L11.2) + migrate-on-change sweep of std, clynx-packages, cairn main in the same phase. "Mig" column = yes/no |
| Safety | Every change receives independent review. Add a fresh verifier only when review fixes touch networking, persistence, security or threading. Bound untrusted counts, lengths and nesting when parsing summaries, manifests or annotations |
| Perf | inference / checking rows A/B on the L4.1 harness; default budget ≤ 1% vortex edit time, row may state another |
| Docs | spec + manual + feature inventory (L2.3) updated in the same change; diagnostics registered (L1.3) before first emission |
| Gate | step gate = build + touched tests (< 5 min); full suites nightly; phase end = full Windows + Linux suite |
| Lanes | Run up to three builder lanes in separate worktrees. After review and any required verification, the lead resolves open questions, merges by fast-forward and pushes |

File shorthand is relative to `src/` for the compiler, `stdlib/std/` for library modules and `tests/` for fixtures.
Use the A1–A8 probe tables to reconstruct cases in the repository before changing behavior. The scratch directories
are evidence, never a CI dependency. For each row, start with the cited probe or benchmark, record the current
diagnostic or counter, make the listed changes and compare the new result with the acceptance column. For cache
and snapshot changes, require cold, warm and edited builds to agree on output, diagnostics and reachable instances.
Run performance comparisons with matching toolchain, flags, cache state and host load. Keep timing targets separate
from work counters. If a row changes observable behavior despite a “no” in the migration column, L11 still applies.

Columns: **Id** | **What** (objective + implementation steps) | **Why** (evidence) | **Ref** (design) | **Files** |
**Gate** (tests + acceptance) | **Deps** | **Risk** | **Mig**.

## 2. Superseded, dropped, renumbered

| Old row | Fate | Reason |
|---|---|---|
| L1.2 receiver-view divergence | dropped | Keep probes p01–p04 in L0.4. Evaluate receiver helper extraction and an explicit `autoref` flag only in L-OWN.8 (A1 §6) |
| L2.1, L2.2 parity | dropped | one frontend after L0.4 |
| L3.6 `program_import` alias spelling | dropped | L0.4 removed `src/frontend_cx/program_import.cpp` and the frontend hooks that could reach it |
| L3.1 | = L-OWN.3 | scope widened: any `&mut` field through `&mut` (A1 §7) |
| L3.2 | = L-OWN.4 | split a (`==` temporaries) / b (rvalue field place) |
| L3.3 | ⊂ L3.3 structured diagnostics (A7 8.3) | wording fix is one case of structured diagnostics |
| L3.4 | = L-OWN.1, raised to phase 0 | soundness bug, not precision |
| L4.3 generic slices first | reordered: L4.3 = instance verdict cache after L4.2 | slices attack ~6.5% of vortex body lines; taint blocks ~90% (A6 §6) |
| L5.1 export index | renumbered L5.2 | A5 order: COMDAT + hygiene first |
| L5.2 vendor requirements | renumbered L5.1b (`@link::library`) | A5 |
| L5.3 profile uuid | closed | answered by A5 §0–§1 (full-closure loader, unit-live retention, single `.text`, link tables) |
| L6.1 | merged into L2.3 | same file, one row (A7 8.4) |
| L7.5 `context(msg)` | dropped from the row | allocating generic context violates N3; typed `wraps` variants instead (A2 §6, LD-016) |
| L9.1 trusted-op ledger | → LC2 + LC5 | provenance rule + contract shapes replace a ledger of names |
| L9.2 Transfer/Share audit (161) | → LC4, count corrected to 173 | verified code lines: Transfer 100, Share 58, ReloadSafe 15 |
| L9.4 unsafe review by class | → LC4 | tagged SAFETY classes |
| L10 8-step list | → L10.0–L10.11 (A4) | order fixed: pinning before borrowing children |
| A7 8.9 "new L7.7" | renumbered L7.12 | collides with A2's L7.7 lazy `defer` |
| A7 8.1–8.8 | 8.1 = L3.7; 8.2 ⊂ L1.3; 8.3 = L3.3; 8.4 = L2.3; 8.5 ⊂ L7.6; 8.6 = L6.3; 8.7 = L6.5; 8.8 = L6.6 | dedupe |
| A8 L-DX.5 bugs | ⊂ L3.7 bug sweep | one sweep row |
| A8 L-DX.9 safe join/select | = L10.6a | same work |
| A1 L-OWN.2 | L0.4 and L-OWN.8 | C++ tests in retirement, receiver refactoring in L-OWN.8 |
| A6 L2.1 amend | dropped | parity gone |

## 3. Phase 0 — correctness and baselines

**All 22 Phase 0 items are complete** at
[`87ffbf68d`](https://github.com/willramanand/crux/commit/87ffbf68db1af5cc7dadad92185ea1c6c8692ddf).
The checker rejects the known false accepts, L4.1 records the baselines and the
integrated checks below account for the Linux rerun. See the
[migration guide](../migration/language.md) for changes to user code.

Hosted Linux Release and Fast checks passed on Clang 23.1.6 and 23.1.7 in
[run 48969460891](https://github.com/willramanand/crux/actions/runs/48969460891) and
[48972791712](https://github.com/willramanand/crux/actions/runs/48972791712).
[Both jobs at `27862a816`](https://github.com/willramanand/crux/actions/runs/48975371436) exposed SQL failures.
[Run 48980956421 at `317aa0c70`](https://github.com/willramanand/crux/actions/runs/48980956421)
confirmed fixes `6397d308d` and `4007a0887`. Windows Release at `3bf981d8c` and `ed14cdf4b` passed 203 tests each
with two skips and no failures. Both Linux jobs passed again at
[`ed14cdf4b`](https://github.com/willramanand/crux/actions/runs/48989856034) after the return change.
After `a6891d999` restored the E0102 manual link to Conversions, both hosted Linux jobs
passed at [`43455a6f0`](https://github.com/willramanand/crux/actions/runs/48997609625).

**Early Phase 2 work.** Implicit moves on return (L-DX.2, revised LD-031) do not count toward Phase 0.
All 49 checks across 27 scenarios passed. These include the s02 field return and the s05 generic return.
The borrow checker comparison covered 831 programs and 13,149 bodies. All four
differences came from expected work limits.

**L3.7 checker changes.** The checker follows [projected results](generic-result-obligations.md)
through nested wrappers (`3bf981d8c`). Substituting `U.Middle.Inner?` for a contextual
`null` now works in normal and forced builds (`99daae13f`). Diagnostics through `119c5bbdd`
explain deferred field loans and identify a single callback whose inferred `void` result
would occupy a field in the returned struct. Typed SQL decoders reject hidden fields
with E0835 unless the record opts into `@meta::fields("all")` (`2c20516f7`).

[Calls on imported constants](imported-constant-receivers.md) now resolve as value calls
(V-024, `e52dec6f8`). A shared reference to a named `ref struct` or `ref enum` carrying only
shared loans can be returned through generic wrappers (`b5d1e9a68`). The s26 arena regression
passes with explicit `&*` reborrows. The original variant still needs L-DX.1 to accept
`&mut` where `&` is expected. [Shared interface receivers](shared-interface-receivers.md)
now support direct method calls on `&&I` (`43455a6f0`). The [ABI regression](std-doc-gate.md)
checks target-specific imports and still expects E0611 for incompatible `bind` declarations
(`3246ccd95`).

The checker tracks [where a callback result needs storage](void-callback-storage.md)
through nested generic calls and composite fields (`7aae9c7b4`). Normal and forced checks,
builds and warm imports report E0102 when a required value is `void`. The diagnostic
points to the callback whose result fills that parameter slot. If no single argument
identifies the source, it points to the call. A callback used only for effects remains legal.

The standard [ordering bound](order-equality-bound.md) supplies `Eq<Self>` in s06.
Equality with a different type cannot satisfy that requirement. Through `e99359f8d`,
the checker substitutes the owner’s type arguments and checks each conditional
specialization against its own operands. Changing a public operand invalidates callers.
Standard library snapshot v13 keeps each conformance with its conditions, preserves the
value requirements introduced in v12 and rejects older snapshots. User specializations
stay out of the shared snapshot.

**Test sequencing.** The TLS client waits for a greeting after the server accepts
the connection (`36f00a8b4`). The Unix socket test checks EOF in each direction
after write shutdown, with both streams still open (`7d867f7fb`). A read racing
with shutdown on Windows remains a separate question. The DNS mock observes the
UDP request before starting the cancellation delay (`cfa524890`). These changes
affect only the tests.

**Integrated checks.** Both [hosted Linux jobs](https://github.com/willramanand/crux/actions/runs/49005577683)
passed at `cfa524890`. The full CTest runs at that revision excluded the `debugger-ext`
and `perf-target` labels. Both hosts skipped `editor-grammars` and `perf-gate-timed`.

| Host | Passed | Failed | Skipped | Elapsed |
|---|---:|---:|---:|---:|
| Windows | 203 | 0 | 2 | 2,822.65 s |
| Ubuntu on WSL | 197 | 1 | 2 | 2,854.18 s |

On Ubuntu, `test_project_link_libraries` assumed that a 2.1-second sleep would take
a library archive past the cache’s two-second age threshold. The WSL clock stepped
back 1.62 seconds during that wait. The unchanged test passed three isolated reruns.
The entire `project-tool-1` shard then passed unchanged in 51.35 s.

Only `tests/test_project.py` changed at `87ffbf68d`. The test waits for the actual
archive age with a monotonic timeout. It still checks the index after a single build.
The compiler and cache rules are unchanged. Both hosts reran the four affected tests,
`project-tool-0`, `project-tool-1`, `project-tool-2` and `work-dirs`. All four passed
on Windows in 185.76 s and on Ubuntu in 56.20 s.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L0.1 | Done. Windows Release at `888abafd9` passed 200 tests, including the df5b shards and std examples | Baseline regressions included debug output drift and SMTP aggregate returns | — | Windows CTest, debug output and return tests | Full suite has zero failures. Record skipped and excluded tests separately | L0.4 | low | no |
| L0.1a | Done. Fixed benchmark cleanup at `ae11a674c` and HTTP shutdown readiness through `2978543d4` | `bench-builds` previously hit WinError 5 on cleanup | — | Windows CTest, build benchmarks, HTTP tests | `4007a0887` passed 203 tests including benchmarks and HTTP in 2,711.58 s with zero failures. Only `editor-grammars` and `perf-gate-timed` skipped | L0.1 | low | no |
| L0.2 | Done. [Linux staging](linux-vendor-stage.md) builds eleven vendors offline with platform-specific SQLite imports and Linux c-ares configuration. See [counter changes](linux-perf-counters.md) | Fixes cover std roots, filesystem timing, [prewarm cancellation](lsp-prewarm-backoff.md) and sealed annotation formatting | — | recipes, scripts, tests | Native Linux at `961fa087e` passed 198 tests with zero failures. Only `editor-grammars` and `perf-gate-timed` skipped | L0.1 | low | no |
| L0.3 | Done. [Linux CI](linux-ci.md) through `448385111` builds Release and runs Fast on Ubuntu x64 for each push | Detect regressions across Clang patches | — | `.github/workflows/linux.yml`, `scripts/ci-linux.sh` | Both versions passed at `448385111` and `ad5d0efea`. See the later SQL rerun above | L0.2 | low | no |
| L0.4 | Done. Changes through `8747b17a8` retired the Clynx frontend, bootstrap, `--frontend`, parity tools and self-hosting docs. Preserved `frontend-cx-final` at `16a3fbaf5`. | The original 550 cases matched. A scan of 841 files found 18 stale `closure_outer` cases fixed in `6258f654e` | D7, A6 §4.2 | parser, driver, CMake, tests | C++ tests cover p01–p04, cross-module views and incremental changes. Windows saw no new reproducible failures. Clean builds took 77.18 s before and 36.67 s after, one sample each | historical tag | high | yes |
| L0.4a | Done. `3aa975caf` covers temporary shared borrows, `char` equality and ordering, and closure scope in sealed methods from `aff30bc0b` | Keep retired frontend regressions covered in C++ | A1 | parser, compiler tests | The parser test and three focused cases passed, the latter on both fast and LLVM backends | L0.4 | low | no |
| L1.1 | Done. `233be4ff5` collects both tools' build inputs and settings. Through `2db395c74` the driver checks the selected executable and the daemon rejects mismatched IDs. See [build identity](build-identity.md) | Ninja audits covered 378 prior omissions. Compiler edits changed the ID and a std comment preserved it. Mixed pairs with identical file metadata passed targeted Windows Release and Linux Debug tests even on a shared socket | D3.3 | `scripts/compiler_identity.cmake`, `compiler_identity.cpp`, `project_main.cpp`, `noop.cpp`, `daemon.cpp` | Quiet Windows trials at `90106e600` measured 73.448 s clean, 7.020 s for one source edit and 0.055 s unchanged. Both tools agreed on the ID (`9615599fa`) | L0.4 | low | no |
| L1.3 | Done. `8d34b17e7` established the [registry](diagnostic-registry.md). Lint, diagnostic splits and fixtures landed through `05fae0052` | E0126 and E0213 distinguish linear and borrowed generic arguments. E0127 covers builtin arity, E0212 ambiguous origins, F0001 formatter failures and E0901 unsupported partial moves | D7.1 | `diagnostic_index.inc`, `scripts/gen_diagnostic_index.py`, `tests/test_diagnostic_registry.py` | The scan went from 62 internal references to zero. Registry checks reject duplicate and missing codes | — | low | no |
| L4.1 | Done. [Object counters](object-validation-counters.md) through `74cc9e17a` track reused and streamed bytes and digest hits. [Summary metrics](summary-metrics.md) through `7ce0eabbe` explain the first blocking effect and cover all seven A6 probes. [Work counts](compiler-work-counts.md) through `19354c40d` split checked bodies, borrow runs, instance requests and creations, and partition keys by user and std code | Both measured edits still required about 98% of cold borrow work | D3.3 | checker, summary, noop, benchmark scripts | [Quiet baselines](vortex-edit-baselines.md) at `9615599fa` cover development and resident profiles on Windows and Linux. Each new instance raised the total from 5,825 to 5,826 and restoring the source returned it to 5,825 | — | low | no |
| L10.0 | Done. [Async handoff](async-handoff.md) through `0942fa32c` derives Transfer and Share from signatures and checks retained slots. Rhift `809023cf` marks five frame loops `@task::local` | `async/p14b` allowed unsafe handoff | D0.1 | async transform, checker, parser, manual 26 and 13 | E0863 at handoff and E0865 at suspension. Generic frames and Transfer-only `@task::no_share` remain checked | L1.3 | med | yes |
| L10.0b | Done. [Cancellation](linear-cancellation.md) through `8e8acdc7e` requires rollback from construction through each suspension. Generic storage checks use final frame layouts | A suspended operation can be dropped before it is polled again | D0.4, §8 | async transform, borrowing, instances, manual 07 and 26 | Reject missing rollback with E0208 and trace one rollback per live value | L10.0 | low | yes |
| L10.0b-list | Done. List cleanup through `f64dcaa6d` destroys initialized slots in place | The concrete check previously failed | §8 | std collections, instances | Force instance rechecking on `ArrayList.drop_range_and_free`. Check each initialized slot drops once | L10.0b | med | no |
| DF.4b | Done. `98aae0a4e` enforces [linear parameter obligations](linear-parameters.md) at the generic definition | An abandoned `<linear T>` escaped normal checking | §8 | checker, borrowing, instances | Reject abandoned parameters in ordinary checks even for plain callers. Accept a consuming body in ordinary and forced checks | L10.0b | med | no |
| L10.0b-result | Done. [Generic result checks](generic-result-obligations.md) through `3a5f42aab` reject the `Holder<Result<i32, i32>>.finish` case | Forced instance checks previously reported E9000 wrapping E0301 | §8 | checker, borrowing, instances | Check, build and editor report E0301 at the call. See L3.7 for associated types | L10.0b | med | no |
| L-OWN.1 | Done. L3.4 [scopes generic instances](instance-identity.md) to their declarations through `4c2ca1c68`. df5b now passes | p07 accepts `min_m` and reports E0205 for `min_n` and `min_o` during checking. The probe snapshot grew 15.2% | D0.2 | checker, std snapshot, LSP | The first seven pairs exceeded the parallel wall budget. In 21 more pairs the median wall ratio was 0.9935. All 28 together met the 1% budget with median wall ratio 0.9958 and CPU ratio 1.0015 (`9615599fa`) | — | med | no |
| LC2 | Done. [Declaration provenance](std-provenance.md) covers the reserved std root, literal traits, builtins, task and interface roles, reflection bounds and descriptors (`a494b880d`), ranges and flags (`848d49cd0`), C layout roles (`e970f8df0`), architecture and SIMD lookup (`9c1f0809f`), reflection wrappers and fast math (`fc1ba0672`) | `capabilities/p01` and `p02` fail with E0116 | SC §3 | modules, `lang_items.hpp`, `builtin_roles.hpp`, checker, annotations, std | Untrusted twins, aliases, re-exports, snapshot parity and the inventory gate cover the roles. [Remaining contract and library checks](std-provenance.md#remaining-module-checks) belong to LC5 and LC7 | L0.4 | low | yes |
| LC1a | Done. `c8f442d79` [visits each shared marker obligation once per query](marker-memo.md) | p06 at depth 24 dropped from 6.36 CPU seconds to under 0.3 on Windows Release | SC §5 | checker | Identical verdicts on 193 inputs and std checks for Windows and Linux targets | — | low | no |
| L10.11a | Done. [Reactor timer heap](reactor-deadlines.md) through `4932f0084` preserves Windows wakes during mixed waits. Custom reactors need `register_timer` and `waker` | The raw Windows wait handle limit remains. Timers no longer consume those slots | D6.10 | task, reactor, timer, context | Focused Windows and Linux runs completed 1,000 concurrent deadlines and 10,000 sleeps | — | low | yes |
| L3.7 | Done. Earlier fixes covered [terminating matches](terminating-match-expressions.md), s09, name lookup and [s19](local-task-results.md). Tests cover [callable `fails`](callable-fails.md), `own` expression type arguments, [closure results and E0414](closure-expression-results.md) through `6e83b5346`, wildcard and nested cleanup through `a7c75b8cd`, and forced `iter::count` and `PgConn.copy_in` loan checks through `053946363` | Ordered parameters need same-type equality. Nested storage requires a value even through generic wrappers | D0.5 | parser, checker, borrowing, lowering, compiler tests | Normal and forced checks agree with builds on `void` storage and equality. Tests cover warm imports, invalid operands and independent specializations. See the integrated results above | L0.4 | low | no |
| L6.3 | Done. `b7fa908a1` selects ABI imports by target, checks interface `@fails` tags and documents existing APIs without changing visibility. See the [std doc gate](std-doc-gate.md) | Windows cleared E0611. Linux cross-target generation cleared 943 E0700 and 37 E0704 errors | D7.5 | `tests/test_doc_examples_std.py`, `doc/check.cpp`, std sources | `doc-examples-std` passed natively on Windows `888abafd9` and Linux `993d1b926` | — | low | no |
| L3.5 | Done. `0390834d3` sets the [SysV variadic register count](fast-sysv-variadics.md) in `al` | Linux calls such as `fcntl` fell back to LLVM | — | `codegen/fast_x64.cpp` | All 73 cold phase6a units used fast_x64 on Linux. LLVM stayed unloaded | L0.2 | low | no |
| L-DX.10 | Done. `f71f36773` added 27 scenarios and 22 variants. Keep each fixture and update its expectation with the owning change | Only 5 of 27 compiled on the first attempt in A8 | A8 | `tests/ergonomics/scenarios`, `tests/test_scenarios.py` | Check exit status and diagnostic sequences for all 49 files. s09 now lowers on both backends and s19 accepts a handled fallible task | — | low | no |

## 4. Phase 1 — foundational simplification

Adopt the principle in the spec and have migration tools ready before the first breaking change of Phase 2.

**Release checks.** The full Ubuntu run at `5e467e721` passed 203 tests
with two skips. The full Windows run at `134ee0b30` passed 207 with two
skips and one failure. Both skipped `editor-grammars` and `perf-gate-timed`.
The Windows reactor test in `conformance-2` expected exit 44 and got 45.
An unrelated wake reproduced the extra poll. The original cause remains
unknown. The [test fix](https://github.com/willramanand/crux/commit/b08bb5cee0b27775a721bc6c90dfd3ed15aaa237)
checks timer deadlines and reactor service. Windows at `4cd9dd800` passed
11 targeted tests including that shard. Both [hosted Linux Fast jobs](https://github.com/willramanand/crux/actions/runs/49033410288)
passed at `d34ae592e`. Before publication, `be9f323e6` passed 22 smoke
tests and the performance gate. [Hosted Linux Fast](https://github.com/willramanand/crux/actions/runs/49038810862)
passed on Clang 23.1.6 and 23.1.7 at that revision. Windows at `dfcd50a04`
passed 209 tests with the same two skips. All six conformance shards
passed, including the reactor regression. Ubuntu at `9c77fe177` passed
the graph, late capability and compact comparison tests and all 17 strict
A7 diagnostics.

**L3.3 progress.** Through `dcb6ccf7b`, `check` and `build` offer
[JSON 1.2](structured-diagnostics.md). Version 1.1 remains the default. The editor
can show where a loan originated and offer the compiler's suggested `move` for an
eligible consuming argument. The user reviews that edit. Both [shared reborrow
cases](borrow-loop-precision.md) now pass. On Ubuntu at `5e467e721` the
checker matched the model on all 300 fast seeds. The 20,000 slow seeds
produced 27 disagreements, four imprecise and 23 over-strict. Neither
tier had an unsound acceptance.

The [A7 replay](diagnostics-a7.md) passed `--require-complete` on Windows
(`4cd9dd800`) and Ubuntu (`5e467e721`). Both `check` and `build` reported the
same 17 errors across 16 programs. All 17 met the criteria. In p02, moving
the discarded owner requires judgment and leaves a separate E0203 error.
Only p14 has a mechanical repair. The editor asks the user to confirm the
missing import because another module could define the same name.

Through `bd2f9c660`, rich output and explicit `--diagnostic-style=plain`
show origins and advice. The editor distinguishes a missing proof from a
rule violation. Hover and `clynx explain` share tested examples for E0202,
E0901 and E0902. Windows review confirmed that all 16 programs retained
their short output and JSON 1.1 reports.

At `5e467e721`, editor actions for E0101, E0110, E0111 and E0412 use
[typed subjects](structured-diagnostics.md#workspace-actions) supplied by
the checker. Through `7280c87c8`, [statement decisions](structured-diagnostics.md#statement-decisions)
for E0301, E0830 and E0601 also use checker facts. Independent review
applied 27 edits and rechecked each without errors. The `try` edit
preserves precedence by grouping the whole operand.

At `bd7ca773f` the editor uses [compiler decisions for E0102](structured-diagnostics.md#type-mismatch-decisions).
The checker offers alternatives for review and keeps adjacent tokens
separate when wrapping a value. It withholds wrappers for out-of-range
literals and payloads that require speculative type checking. A
dereference edit requires a copyable target. Independent review rechecked all 66 edits
across 36 token-boundary cases, 33 floating-point, signed-value and loan
controls, and 99 additional alternatives without errors. A separate
legacy run exposed three further diagnostics after individual edits.
Two were invalid returned borrows and one was a second mismatched operand.
Keep these edits subject to review.

The [migration guide](../migration/language.md)
covers closure return origins and checks after calls with empty borrow
sources. Through `43c61ddb9`, the checker distinguishes the selected
field from a mutable sibling when checking the result.

The [report comparison](structured-diagnostics.md#comparing-reports-across-commands)
checks direct, cached, resident and project commands. Coverage grew from
36 of 113 named rules at `153726149` to 111 of 115 at `a4cf6816a`.
An independent Windows Release replay passed 115 cases and verified an
edit to an imported file and its restoration. The daemon served 1,018
requests. Examples reached 94 of 98 table rules, all ten split rules and
all seven other rules. Earlier checks rejected the four remaining probes.
Examine those paths and check every producer of the 13 rules emitted at
multiple sites. For E0205 report the operation, place and parameter origin
even when no move edit is safe.

**LC1 progress.** At `880ca36bd` Copy and cleanup share storage rules.
At `a45eba9c5` the [signature solver](capability-derivation.md#settling-signatures)
settles nominal traits by strongly connected component. Against `880ca36bd`,
the isolated solver patch matched all 682 Windows Release reports. With
the editor changes, all 682 verdicts still matched. Only the JSON 1.2
report for [the unsafe call](../../tests/ergonomics/scenarios/s25_custom_allocator/fail_unsafe_fn_body.cx)
changed. E0830 gained the `unsafe.missing-block` rule, the attempted
operation and a safety note. The integrated revision matched all 28
focused reports and passed five CTests, 17 compiler tests, six editor
tests and one project test.

At `23763f138` the checker also settles [instances first formed in bodies](capability-derivation.md#instances-first-formed-after-signatures).
A recursive owner could satisfy Copy incorrectly and skip its destructor.
The checker now rejects that copy. The cleanup test runs the destructor
exactly once.
All 16 previously failing cases pass. Before rebase the isolated patch
matched all 682 Windows Release reports. The integrated build passed eight
Release CTests. Two earlier checks can still use provisional information.
A recursive Copy bound can pass before all fields resolve. An array in
a nested generic field can evade storage checks when the type first
appears in a signature. Recheck both after the traits settle.

**Manual and feature checks.** The [manual runner](manual-limitations.md) checks
each marked compiler limitation against an `expect-error` example. Separate tests
cover tool and target restrictions. Windows passed all 34 new examples and 24 runner
tests. A link in chapter 12 broke the hosted manual build at `3e7c965b4`.
`113217fe9` corrected it. The site passed locally on Windows and Ubuntu.
Ubuntu Release passed 20 focused CTests, 11 compiler tests and four editor tests.
Of 515 manual examples, 508 passed and seven retained their existing exclusions.
No vendor examples were skipped.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L6.7 | The [design evaluation](inference-principle-evaluation.md) at `da9038380` applies F1–F8 to implicit returns and the rejected last-use proposal. The Windows F4 trial at `917ea7839` matched work counts and met the 5% borrow-heavy time budget. Contention and spread left the 1% edit budget unresolved | Later changes depend on the Complexity and Inference Principle and the Inference-Publication Rule | D §0.2–0.3, D3.1 | spec | Repeat matched edits on a quiet host to resolve the 1% budget. Obtain approval and adopt the principle, the rule and the criteria in the spec | — | low | no |
| L11.1 | Ongoing. The [migration guide](../migration/language.md) covers Phase 0 ownership and callbacks through `76359aa13`, capability schema 2.0 through `3e7c965b4` and borrow-source checks through `43c61ddb9`. Add guidance for copies rejected since `23763f138` and subsequent breaking corrections | Breaking changes require migration guidance | D7.8 | docs/migration | Record each break with its ID, revision, reason, old and new examples, search pattern, rewrite, diagnostic and verification | — | low | — |
| L11.2 | `clynx fix --migrate <id>` or `--migrate all` applies mechanical fix-its (dry-run diff default) | mechanical migration for users + agents | D7.8 | fix-it engine (needs L3.3 `fixes[]`) | For each ID and `all`, compare preview and applied edits, verify no preview writes, recheck the result and require an empty second diff. Reject stale or overlapping edits without partial writes. Refer judgment calls to the guide | L3.3 | med | — |
| L11.3 | Write the self-contained agent pack in docs/migration/AGENT-BRIEF.md | user decision | D7.8 | docs | Dry run on a disposable package copy using only the brief. Pin the compiler, preview and apply applicable edits, resolve manual IDs, build, test and record gaps and rerun results | L11.1, L11.2 | low | — |
| L3.3 | Partial. Comparisons reach 111 of 115 rules. Check remaining producers and retain E0205 facts when withholding edits. Verify `kind`, `rule`, `origin[]` and `fixes[]` for E0202/3/4/5/7/8/9, E0302, E0863 and E0902 | A7 §3 found no notes or fixes on its probes and 43 editor message or code matches | D7.2 | diagnostic_render.cpp, checkers, lsp/features_actions.cpp | Verify JSON per code and test editor actions. Require at least 8/10 and an accurate kind for each diagnostic across all 16 probes, plus a nonempty fix for every mechanical repair | L1.3, L0.4 | med | no |
| L2.3 | Done. The [feature inventory](feature-inventory.md) in [features.toml](../../features.toml) maps compiler stages, snapshots, LSP, diagnostics and tests. It generates capability schema 2.0 for both tools, the README table and the spec appendix (`4e752f1ad`, `405cd3e72`). Generators remain experimental | A7 §5 found at least 11 inaccurate entries in the earlier report | D7.3 | features.toml, scripts/gen_features.py, tests/test_features.py | Windows and Ubuntu each passed 110 positive cases and 77 negative cases with the exact expected diagnostic | L6.2 | low | yes |
| L6.2 | Done through `113217fe9`. Corrections cover `i128`, `ArrayList` transfer, return sources, default methods, `map_error`, destructors, planned `@codegen::naked`, README claims, stages, UTF-8 headings, allocator requirements and UUID linking | A7 §5.1–5.2, A2 §5, A8 B6/B7, A5 §8 | D7 | spec, manual, README | The manual build fails if a marked restriction lacks a matching example, the example compiles or the code differs | — | low | no |
| L6.5 | Done through `da4baaec1`. The [decision index](../ledger.md) resolves all 1,120 cited IDs among 1,123 entries. The [history](../history.md) pins 62 original documents. All 80 architecture documents state their status and review revision | The documentation consolidation removed the original design records from the working tree | D7.6 | scripts/check_rationale.py, scripts/check_doc_links.py | Offline Fast tests found no broken Markdown links or unresolved decisions. The history check also verified the pinned sources | L2.3 | low | no |
| L6.6 | Naming sweep Crux → Clynx in user-visible output (binaries, env, cache dir, schema, messages) | A7 §6 | D7.7 | strings, CMake | Check both tools, help, errors, JSON, environment and cache selection. Clynx is canonical. List and test each documented legacy alias, reject any unexplained Crux spelling | L0.4 | low | yes |
| LC1 | Partial. Recheck recursive bounds and nested array storage after settlement. Track per-property proof dependencies and share generic formulas. Unify marker, Plain, zero-validity and type queries under `caps()`. Serialize capabilities and verify snapshot hydration | Separate traversals can repeat work or disagree (A3 §2) | SC §5 | `src/capabilities.def`, `src/capability_graph.cpp`, `src/checker.cpp`, `src/crux.hpp`, `src/std_snapshot.cpp` | Match verdicts and diagnostics across std and tests, compare hydrated and clean builds, and demonstrate linear work on p06 | LC1a, L0.4 | med | no |
| LC3 | `impl not X;` + redundant-`impl unsafe` lint (error in std); migrate 8 phantom fields; delete redundant opt-ins; fix MySql SAFETY doc | A3 C2, p04 | SC §4 | parser, checker, std files listed in SC §1 | `impl not Share` then `T: Share` → E0863 "opted out at"; lint fires on fixed_bit_set | LC1 | low | yes |
| LC4a | Audit unsafe generic containers, erased owners and cross-thread handoffs before changing storage or borrowing. Record escape points, destructor order, affinity and required bounds per type. Correct the MySql comment | A3 p04/p07, D2.2 | SC §9 | stdlib/std, checker.cpp, tests/test_compiler.py | each type has a reviewed contract, a non-Transfer negative test where applicable, a positive valid owner and a drop-count test. Block the flip on any unresolved escape | LC3 | high | no |
| LC6 | Check opt-in public Copy and Plain promises, including conditional generic promises. Retain private inference and layout dependencies. Reject unsafe overrides | A3 C1, LD-041 | SC §2, D1.1 | checker.cpp, interface_text 33545 | reject invalid promises at their declarations. Preview eligible exports and affected callers without automatically publishing incidental guarantees | LC1 | med | yes |
| L7.12 | Surface consolidation: delete `pub(std)` (816) → `pub(pkg)`; unreserve `public`, `spawn` and `tasks`; `inline`/`noinline` → `@codegen::*`; lang constructs resolve lang items without import (`gen fn`, `size_of`) | A7 §7 #8–9 | D1.5 | parser.cpp:30, std | old spellings hit a migration diagnostic; sweeps done | L3.3, LC2 | med | yes |

## 5. Phase 2 — ownership and borrowing ergonomics

Gate: vortex + std + packages build after sweeps; borrow-work counter within budget.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L-OWN.3 | (= L3.1) canonicalise implicit `&mut` place reborrow to `&mut *place`; delete 38 workarounds (std 31, packages 7; e.g. array_list.cx:686, weft ws.cx:337–433) | probe `ownership/p05` | D2.6 | borrowing.cpp 6357–6420, checker | v1/v2/v7 accept; conflict variant E0202; synthesized Borrow keeps operand span | L0.4 | low | no |
| L-OWN.4 | (= L3.2a/b) same-full-expression temporaries in `store_scan`; rvalue field place | probe `ownership/p06` | D2.6 | borrowing.cpp 4960, 5244, 6115 | t1/t12/t14 accept; `let v = temp().view()` stays E0902 with "bind" fix-it; dropck test for temporaries with destructors | L0.4 | med | no |
| L-DX.1 | `&mut T → &T` coercion at known non-generic expected types; none during generic inference | vortex `&*` 774 | D2.4 | checker.cpp `coerce` ~13930; spec §6 | `fail_no_mut_to_shared_coercion.cx` compiles; write-while-shared E0202; vortex green | — | low | no |
| L-DX.2 | Done through `343007053`. [Return moves](return-moves.md) cover owned bindings and fields, including by-value `self`, arrow results, built-in `ok` and `err` payloads and selected `if` and `match` values | 3,110 direct return candidates (audit §3) | D2.5, revised LD-031 | checker, spec, manual, migration guide | Tests cover remaining-field drops, deferred reads, loans, closures, coercions, forced instances and editor diagnostics. Ordinary calls retain their move checks | L0.1 | low | optional |
| L-OWN.5 | Instance-level borrowedness; `ref` only on pub types with literal loan fields; merge std twins (BufReader/Reader) | probes p09 r1–r3; twins | D2.1 | checker `contains_borrow`, E0207 sites, borrowing.cpp ref-struct paths | r1–r3 accept for `u32`, reject for `&u32`; pub literal-loan type without `ref` → error + fix-it; audit "ref instance never on heap" assumptions | L-OWN.1, LC4a | med | yes |
| L-OWN.6 | Prototype borrowed parameters and an `Owned` bound (LD-017). Audit unsafe containers and prove loan containment before considering a default change or deleting `<ref T>` and `ref type` | ~590 `<ref T>`; user-unfixable E0204 | D2.2 | checker instantiate_type, bounds, borrowing.cpp generic-body rules, std | p09 r4–r6 accept; borrowed closure to `thread::start` → "needs Owned"; `ArrayList<StringView>` local ok / stored in owned struct rejected; **borrow work ≤ +5% on synthetic vortex**; audit list closed | L-OWN.5, L4.1, LC4a | **high** | yes |
| L-OWN.7 | Redundant-`from` lint + `clynx fix` sweep; then union default for ≥2 borrowed inputs + caller diagnostic; manual ch6:4 fix | 527 bare `from self`; 528 elidable | D2.3 | checker, lint | Run p10 f1–f6. Only redundant clauses disappear. Both inputs remain borrowed under the union, while an explicit narrower origin releases the unrelated input. Reject a false origin | L3.3 | low | yes |
| L-DX.7 | `for` over exclusive view yields `&mut`; Iterator default methods | A8 C7 | D2.7 | checker for-loop, std/iter.cx | Run the s08, s18 and s22 exclusive iteration regressions and check the mutations. Exercise iterator defaults. Shared iteration must still reject writes. Retain independent cases such as s18 void tasks with their own expectations | L-OWN.6 | med | yes |
| L-DX.8 | Receiver-driven method lookup (defining module of the receiver type) | A8 C9 | D2.9 | checker `find_method` | s04 without `import std::string`; ambiguity rules tested | L7.12 | med | no |
| L7.2 | `Deref`/`DerefMut` (receiver + field access only; own methods win + shadow lint; hover shows step; never auto-`.lock()`) | `.get()` chains (A8 C8) | D2.9 | checker.cpp, stdlib/std/ops.cx, LSP navigation | own methods win, ambiguous candidates reject, no implicit lock, hover shows each step | — | med | no |

## 6. Phase 3 — incremental semantic architecture

Gate: clean == incremental on vortex, classic and incremental_fuzz at every step.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L4.2 | Effect log + replay: every `++body_effects` → `record_effect`; summary v4 `fx` lines; replay in `take_summary`; mark stays an assertion under `--verify-incremental` | taint: vortex 1,500/1,512 units, borrow work 98.1% of cold | D3.2 | checker.cpp, summary.hpp/.cpp, borrowing.cpp | vortex edit `units_summarized` ≥ 1,400, borrow work ≤ 30% of cold, outputs identical; tampered `fx` → SummaryStale (security review) | L4.1 | med | no |
| L4.2b | Partition / placement memo keyed by unit effect multiset | partition took 835 ms of 4,941 ms in the Linux sample (audit §3) | D3.3 | codegen/cgu.cpp, instances.cpp, main.cpp:2920 | Compare the same L4.1 edit with and without the memo on a quiet host. Median partition time ≤ 20% of the pre-memo baseline with identical placement and output | L4.2 | med | no |
| L4.3 | Instance verdict cache (template fingerprint + canonical substitution + layouts + impl identities + consts) | next cost after taint | D3.3 | instances.cpp, checker instance clone path | Count new and invalidated instances separately. Unchanged verdicts are reused. Change one input at a time including layout, receiver and result dependencies. Verify exact affected rechecks from simple generics through closures and async | L4.2, L-OWN.1 | med | no |
| L4.4 | Split surface hash: decl / layout / borrow-export / inline; importer key uses only consumed parts | early cutoff (A6 §2.2) | D3.3 | checker.cpp 33545–34440, build_cache.cpp | Change one fact at a time, including a replace bit. Only callers consuming that fact change keys. Preserve cold-build behavior after each edit and restore | L4.2 | med | no |
| L-OWN.8 | Extract `resolve_call_receiver_view` and distinguish autoref from an explicit loan. Receiver views package-scoped: package-internal summary section; fix-it for cross-package rejects; hover + api-diff; summary-edge counter | 0 published views; location-dependent acceptance | D2.8 | borrowing.cpp helper, summary, LSP | same-package accept without view; cross-package reject + fix-it; incremental callee view change | L4.4, L0.4 | med | no |
| L4.5 | Metadata + memory: stop rebuilding whole-program manifest/JSON per edit; memory sampling at 1/4/default workers | no-op spends 138 of 146 ms validating manifest at 1M lines | D3.3 | noop.cpp, manifest | record peak memory by worker count, reduce bytes rehashed on no-op, verify unchanged artifacts | L4.1 | low | no |
| L4.6 | Diagnose the sqluuid warm miss with strict snapshot rejection tracing. Async operation support already shipped in v4 (`4a071d4a9`, `e866aef8b`). Check incomplete wiring, synthesized methods and dropped dependencies before changing eligibility | A5 §1.4, 153 modules | D5 | std_snapshot.cpp:5929–5967, 6281–6312, tests | `std_snapshot_hit=1` warm on eligible sql facade imports. Compare snapshot on/off diagnostics and behavior. Incomplete snapshots must still be refused | L4.1 | med | no |
| L4.7 | Continue cross-package inlining A4–A7 | avoid repeated cross-package codegen work | [inline plan](xpkg-inline.md) | use its implementation map and preserve producer fingerprints | Run A4–A7 before SQL split phase B. Verify producer fingerprints and clean versus edited behavior. Record quiet clean and incremental A/B times for C1 and C3. Require no slowdown | earlier inline stages | med | no |
| L4.8 | Quiet-host Windows baseline incl. link of 1,570 objects; O2 private edit + link-only profiled | contended-host numbers unusable (A6 §1.4) | D3.3 | bench scripts | Record matched O2 edit and link-only samples with spread, full versus no LLVM debug info and the 1,570-object case. Report whether the 400 ms edit target is met. Do not change defaults on a noisy result | L4.1 | low | no |
| L4.9 | Per-package checked snapshots (generalise std snapshot) | end state: edit checks only edited package | D3.3 | std_snapshot.cpp generalised | For each field compare hydration with a fresh check, then remove or corrupt it and confirm rejection of incomplete records. A private body edit checks only the edited package. Recheck affected importers on public change | L4.2, L4.2b, L4.3, L4.4, L-OWN.8 | high (schema) | no |
| L4.10 | Parallel body checking via `BodyResult` | cold `.bodies` scaling | D3.3 | `Phases::bodies` | byte-identical outputs at 1/N workers; TSan | L4.2 | med (threading) | no |
| L1.4 | `--emit-deps` depfile from the no-op input manifest | external build systems; ID closure check | D3.3 | main.cpp, noop.cpp | depfile ⊇ opened files | L1.1 | low | no |
| L0.4-daemon | Restore daemon reuse of parsed syntax trees with a bounded C++ codec | Retirement removed the old codec | L0.4 | daemon, parser, codec tests | Measure reparsing first. On an unchanged warm request show reuse and a complete round trip. Change an input and verify invalidation. Reject malformed, oversized and truncated records and match a fresh parse | L0.4 | high | no |

## 7. Phase 4 — callables and resource management

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L7.3 | Contextual closure typing: params + return from Fn bound / `&Fn` / `own Fn` / fn ptr / field / typed let; generic `U` from `=>` body; without immediate context require locally typed parameters, infer the expression result, reject silent void and never consult later calls (LD-032); bare `f: FnMut(..)` anonymous bound | 504/681 written returns; >85% have context | D4.1 | parser.cpp closure_literal, checker call-arg inference order | each context kind; `Iter.map` generic `U`; B3 regression; sweep drops ≥ 80% of annotations; ≤ 1% vortex edit | L3.7 | med | no |
| L7.8 | Proposed separately from contextual typing. Move-capture inference (M1 body-move, M2 copyable in owning context) | capture lists 100% `move` | D4.3 | checker `scan_closure` | E0205 cases accepted; E0201 note; mutation of inferred copy rejected | L7.3 | low-med | no |
| L7.4 | `&mut FnOnce(A): R [+ Transfer]`; delete `erase_borrowed_once` (service.cx:576) | only unsafe closure eraser in std | D4.3 | checker call-interface conformance, lowering vtable `call_once` + drop flag | call once / twice (E0201) / never (caller drops) / cross-thread scoped | L7.3 | med | no |
| L-DX.4 | Capture-free `own Fn` (fn item / capture-free literal, null env, no alloc) | dummy captures in weft | D4.3 | checker `boxed_closure`, `owned_closure_coercion` | s11 fail_* pass; alloc count 0 | — | low | no |
| L7.9 | Generic fn values + generic non-header `export C fn` + `ffi::callback` | per-type hand trampolines | D4.3 | checker, lowering, symbol naming | pointer to instance; C trampoline per closure type; `--emit-llvm` ABI diff unchanged | L7.3 | med | no |
| L7.10 | Callable hygiene: `fails` in callable types; lint "bound stricter than needed" + redundant `ref` on Fn bounds (57); std `retain`/`sort_by` kinds | A2 §4 #9 | D4.3 | parser, lint, std | Check matching and incompatible `fails` signatures. Flag excess bounds and redundant `ref`, leave required ones intact, and run migrated std callers of `retain` and `sort_by` | L7.3 | low | yes |
| L7.7 | Lazy `defer stmt` or `defer { … }` (checked + emitted per exit; no captures; no control transfer or await out); retain the 23 ProjectThoth sites from the audit and migrate them only if requested | `defer b.flush(); b.push(4);` E0202; 0 uses in std/packages/vortex | D4.2 | spec §9, parser, borrowing.cpp exit edges, lowering | X6 shape accepted; exit-time value; control transfer rejected; results handled | L3.3 | med | yes |
| L7.11 | `consume self;` (type's module only) skips destructor; document X5 and X7 | linear commit idiom needs destructuring today | D4.5 | parser, checker | Txn commit skips only the outer drop, fields drop once, rollback remains intact on error, invalid receiver or remaining linear field rejected | — | low | no |
| L-DX.3 | Opt-in derived Eq/Hash/Order via `const for` default bodies; remove std.hash/Flags privilege | 52 hand impls; std-only privilege (checker 30083) | D1.3 | std/ops.cx, checker | `probe_enum_eq.cx`; field-not-Eq diagnostic; default-body perf on L4.1 | LC2 | med | no |
| L-DX.6 | `own I` + `std::any` (owned fat ptr, drop slot, `new T as own I`, downcast) | weft di.cx unsafe | D2.9 | checker 5439, lowering vtable, std/any.cx | Run the former E0901 case. Check both successful and failed downcasts for a single drop and reject handoff of a non-Transfer value | LC4a | **high** | no |
| L7.6 | Teaching tables (callback decision, exit behavior = design §8 matrix backed by trace tests p10–p16) + LSP ownership hovers (view, origin, Caps + failing path, captures, live-across-await, alloc marker) | A2, A7 8.5 | D7.4, §8 | manual, lsp/features_navigation.cpp | each matrix cell has a trace test; hover tests; live editor check | L3.3, L-OWN.8 | med | no |
| LD-035 | Make BufWriter linear. Require recoverable `finish` or explicit `abort`. Preserve unwritten bytes and keep durability separate | LD-035, current drop ignores flush failure | D4.6 | stdlib/std/io/buffered.cx, tests | inject short writes and failures. Caller-directed retry writes the tail once. Error cleanup, cancellation and drop never retry. Reject incomplete success paths | L10.0b | high | yes |

## 8. Phase 5 — std consolidation

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L5.0 | fast_x64 per-function COMDAT + `/OPT:REF` / `--gc-sections` | single `.text`; `Uuid.nil()` O0 = 1.23 MB, links bcrypt | D5 | codegen/fast_x64.cpp ~3305/6255, main.cpp ~4211 | uuid O0 exe < 250 KB, no bcrypt import; PDB line tables valid | — | med (COFF section limits) | no |
| L5.1a | Std import hygiene: leaves not facades; split `crypto::kdf`; lint "no facade import inside std" | 37% via facades | D5 | 239 std files, sql/pg/auth.cx:18 | uuid closure ≤ 25 modules; 0 facade imports in std | — | low | no |
| L5.1b | Link demand from reached externs + `@link::library`; delete tables modules.cpp:2347/2385, main.cpp:2958 | hardcoded vendor tables | D5, SC §7 D | reachability.cpp, sys/vendor | sqluuid builds on Linux without vendor libs; security: bounded lib name charset + count | — | low | no |
| L5.2 | Export index (old L5.1) | full-closure loader (modules.cpp ~1668) | D5 | summaries, std_snapshot.cpp, modules.cpp follow/visit | sqluuid ≤ uuid + 2 modules; coherence fixtures | L5.1a, L4.6 | med | no |
| L5.3 | Declaration-only std loading | — | D5 | loader | uuid cold check loads bodies only of reached modules | L5.2 | med | no |
| L5.4 | Derived contract card (alloc / panics / blocks / thread) in doc JSON, HTML, hover; `--check-conventions`. Document `new T` allocation vs `T.new()` construction. Flag hidden allocation (LD-040) | 139 prose panic mentions, 0 tags | D5 | doc generator, reachability | 100% pub fns carry a card; golden for 10 fns, including allocating and allocation-free constructors | — | low | no |
| L5.5 | Naming sweep (`try_` = fails only; `_in` allocator; Duration; iterator/error names; `_to` encoders) | A5 §3 | D5 | std | guide entries, fix-it tests and std suite green | L5.4 | low (wide churn) | yes |
| L5.6 | Consolidation: one stream interface family, delete SqlCancel, AsyncIoResult/AsyncTlsResult, private hex/base64/ascii/int-parse copies; File impl Flush; BufRead; BufReader `using(alloc)` | A5 §3.2 | D5 | std | unique definitions verified by search, migrated std suite and round-trip stream tests green | L7.1, L7.5 | med | yes |
| L7.1 | StringView `impl Eq, Order, Hash`; `==` across String/StringView; delete 5 `same_sv` + consumer `eq_sv` | probe `stdlib/sveq` E0102 | D5 | std | Equal byte sequences must compare equal and hash alike. Check unequal prefixes, empty strings, Unicode and both String and StringView comparison orders. Verify ordering agrees with equality. Remove duplicate helpers and run migrated callers | — | low | yes |
| L7.5 | Result as sealed std owner + `map_err, or_err, ok, err, is_ok, is_err, unwrap_or, unwrap_or_else`; no generic allocating `context()` | 49% of mapping arms drop the cause | D4.4 | parser.cpp:5556, std/result.cx | try + map_err chains; `wraps` unchanged | L7.3 | low | yes |
| LD-033 | Add opt-in debug traces for error returns | reconcile the trace promise with observed behavior | D4.4 | compiler options, lowering, runtime | trace propagation when enabled. Verify identical generated code, ABI and storage with tracing off against a trace-free build | L1.1 | med | no |
| LD-034 | Defer let-else. Count nested matches remaining after Result adapters | avoid redundant syntax | D4.4 | std and consumer scenarios A8 | publish before and after counts. Any later proposal must require a diverging else and equivalent exit cleanup | L7.5 | low | no |
| LD-039 | Defer borrowed errors. Test provenance across propagation, wrapping, temporaries and suspension | avoid escaping payloads | D4.4 | checker.cpp, borrowing.cpp, async_transform.cpp, tests | require a proof and negative escape cases for each path before reconsideration | loan and async test coverage | high | no |
| LC5 | Sealed contract shapes: `Region` unsafe interface + `create` lang item, `NoDrop` bound, StableList, scope / foreign-symbol lang items, `Unique<T>`; delete name-keyed tables | fresh_loan etc. keyed by fn names (A3 C10) | SC §6 | checker 26670–26675, 26923–26951, 27133–27142, 11723–11731; std/memory | arena suite; user pool implementing Region (+); same-shape non-lang fn (−); "no `&self` free" fuzz per impl | LC2, LC1 | med | yes |
| L5.7 | Retain HTTP and general primitives including the SQL interface and pool. Extract database drivers including SQLite and ODBC, SMTP and policy helpers to first-party packages | A5 §4, LD-038 | D5 | stdlib/std, clynx-packages/packages | test migrated consumers and driver targets. Compare QUIC/H3 import and link costs after L5.1b before deciding its placement | sql-split, L5.1b | high | yes |

## 9. Phase 6 — async and concurrency

Recommended sequence after L10.0, L10.0b and L10.11a in Phase 0.

L10.1 → (L10.2 ∥ L10.3) → L10.4 → L10.5 → (L10.6b ∥ L10.6c) → L10.7 → L10.8 → L10.9 → L10.10 → L10.11b–d.

The Deps column gives mandatory prerequisites. Also enforce the phase gates,
the [dated ledger](language-decision-ledger.md) and the safety requirements
in [design D6](language-simplification-design.md#d6-async-and-concurrency)
and the [async plan](async.md). The sequence above guides scheduling of
otherwise independent work. For example, L10.6a can ship after L10.0, subject
to LD-036. Pinning and frame cleanup must precede borrowing children. L10.7
requires all three parts of L10.6. L10.8 also requires L7.7 and L10.5.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L10.1 | Diag quality: parse `async` in interface / closure / `async gen` → E0901 "not yet"; recursion hint names the hand state machine | E0003 today (p03/p05/p08) | D6.9 | parser, checker | p03/p05/p08 → E0901 | L1.3 | low | no |
| L10.2 | Parking `block_on` + `block_on_spin` + `block_on_with(park)`; leaves return `unsupported` instead of blocking; rhift `async_wait.cx` migration | >1M polls in 500 ms (p11) | D6.2 | task.cx, thread.cx/sys futex, timer.cx, context.cx | In the 500 ms p11 wait require at most three polls and near-zero CPU time on the waiting thread. Record both measurements. Check wake after parking and stale wake under ASan, explicit spin, custom parking, unsupported leaves and freestanding link | — | low | yes |
| L10.3 | `task::Context` → `task::Cx` + `task::waker` split | naming (D1126); 05's `PollCx` not taken (LD-015) | D6.8 | std/task, consumers | Migrate signatures and imports, rerun the rewrite with no changes, build callers on both hosts and test wake delivery. Keep cancellation context distinct | — | low | yes |
| L10.4 | Flow-based pinning: `pin` param modifier, structural `fixed`, pin facts with P1–P5, E0211, one shared post-check pass; `Operation.poll(pin self)`; std `&mut self` audit for Fixed holders; safe `spawn_in(pin slot)` | D1127 audit rows 8–13, 19 gaps (A4 C3) | D6.3 | parser, AST, new pass, std/task | ≥ 25-case adversarial matrix (accept + reject per audit row), debug + release; guards fail on old compiler; written proof sketch | L10.1, L10.3 | **high** (memory safety) | yes |
| L10.5 | Lift E0209 for `async fn` + frame drop-order guarantee + sync `defer` across await; remove async_sql `AtomicShared`/Mutex dodge | p02/p09/p18; 92 + 90 sites | D6.3 | async_transform.cpp:720–817, lowering/async.cpp:282 | p02/p09/p18 run under ASan; drop order per state; A/B fewer atomics/locks per query | L10.4, L7.7 | **high** | yes |
| L10.6a | Library `join`, `join3`, `select` and `Either` (L-DX.9) | Replace unsafe app helpers | D6.4 | std/task | Test completion, the losing borrow, cancellation, repoll and a constantly ready peer. Keep repeated borrowed `select` restricted until both address stability and progress are proved (LD-036) | L10.0 | med | no |
| L10.6b | `async let` children inside the frame | Scoped children may borrow locals | D6.4 | parser, transform, std/task | Accept disjoint borrows and reject conflicts with E0202. Trace drops at every state and require no added allocations | L10.5 | med | no |
| L10.6c | `Group`, `.Op` paths and the LocalExecutor ready queue | Dynamic child counts need scoped completion | D6.4 | std/task, transform | Test operation lookup, group completion and cancellation. Wake across threads under TSan with no lost wake, duplicate completion or race | L10.5 | med | no |
| L10.7 | Cancellation: ambient `Cx.scope`, leaf rule, `timeout/shield/cancel_scope/checkpoint/yield_now`; `block_on` root ctx + `block_on_ctx`; trace tests incl. live linear | A4 C6 | D6.5 | std/task, context.cx | Trace rollback before polling, at every suspension, after partial moves, during `try` and after completion. Release once and test expired deadlines and shields. Leaf check overhead ≤ 1% on `tcp_1000_echo` | L10.6a, L10.6b, L10.6c | med | no |
| L10.8 | `defer await expr;` shielded under executor grace; `AsyncTlsStream` close_notify through it; `async drop fn` deferred | A4 C7 | D6.7 | parser, transform | close_notify on graceful exits, synchronous fallback on abrupt drop or grace timeout, exactly one resource release | L7.7, L10.5, L10.7 | med | no |
| L10.9 | `@task::not_across_await` → E0923 on MutexGuard, RwLock guards, cell guards, MainThread tokens | p13 accepted | D6.6 | transform, std | p13 → E0923 | L1.3 | low | yes |
| L10.10 | Prototype lending Fn. Proposed forms include async fn in interfaces (static, `H.m.Op`, `ErasedOp` caller storage), async closures, `task::boxed` recursion, `async fn main`, streams / `async gen` last | A4 C9 | D6.9 | parser, checker, std | Reject overlapping mutable calls and allow sequential reuse after the loan ends. Consider AsyncFn only on evidence of insufficient bounds (LD-037). Require positive and negative fixtures per proposed form and explicit storage for recursion. Keep generators experimental pending shared lowering, frame and cleanup comparisons (LD-030) | L10.6a, L10.6b, L10.6c | med | no |
| L10.11 | (b) `blocking::Pool` + DNS off executor (async_tcp.cx:795); (c) async channel / `Notify` / jobs-handle-as-Operation; (d) `LocalExecutor.run_for(budget)` | A4 C10 | D6.10 | std/task | DNS leaves the polling thread, channel wakes once, budget bounds ticks, freestanding links without reactor | L10.2 | low | no |

## 10. Phase 7 — validation and hardening

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| LC4 | Tagged SAFETY audit (= L9.2 + L9.4): `/// SAFETY(<class>)` lint (error in std); tag 173 opt-ins + 1,798 blocks; `Unique<T>` removes M1 (28); M7 (49) human audit; recheck LC4a contracts after the generic changes; per-class test template; compile-fail test with non-transferable element per generic container | 20% of blocks have SAFETY comments; MySql doc false | SC §9 | std, lint | count per class tagged + reviewed; per-container compile-fail tests | LC3, LC4a, LC5 | low (volume) | no |
| LC7 | Remove D-bucket std knowledge: `@runtime::hook`, `@link::library`, `const fn` for const_constructors, general derive for Flags/Hash, `@test` | 61 sites | SC §7 | modules.cpp, checker, build_cache.cpp:839–845, lowering/abi.cpp:691–695 | 0 D-bucket string compares (grep gate) | LC2, L-DX.3, L5.1b | low | no |
| LC8 | InteriorMut is Transfer iff contents Transfer (never Share); explicit `impl not Transfer` on MainThread, reactor `local_only` and every type found by the audit | Rust rule; intent rides on accident (p07) | D1.4 | checker / caps table | audit list closed; MainThread still rejected by `thread::start`; deleted `impl unsafe Transfer` lines counted | LC3, LC4 | med | yes |
| L9.3 | Backend matrix: bounds/overflow/shift/misaligned/cleanup through fast x64, LLVM debug, LLVM opt; fallback counted separately | N12 | — | tests | For each operation and backend compare the expected result, trap or diagnostic and cleanup trace in every applicable mode. No optimized check loss. Record actual backend per run. Fallback leaves the intended cell unverified | — | low | no |
| L9.5 | Panic across C API: `--deny-panic-from` example + fallible wrapper | N14 | — | manual ch17 | example builds | — | low | no |
| L6.4 | Flaky / stale gates: LSP incremental counter test, perf gate schema, dead doc links | — | — | tests | Pin the toolchain and counter schema. In 20 consecutive runs require the correct LSP document version and analysis generation, valid performance counters and zero broken links. Log failures and reset the streak on a fix | — | low | no |
| L8.1 | `check --target T --test` compiles test programs; `--lint` covers `tests/`; `slice::eq` inference; u8 ascii import rule; fmt long lines; lockfile line endings | papercuts | — | project_main.cpp, checker.cpp, formatter.cpp | invalid test programs fail check and lint, inference and import fixtures pass, formatting and lockfile rewrites are idempotent | — | low | no |
| L8.2 | Needless-`discard` lint — **measure first** what share of vortex's ~9.3k `discard` are needless | A8 §7 | D2.9 | lint | Publish counts, denominator and examples before adding a lint. Test needless and required discards plus silencing. Preserve E0301 on unhandled results | — | low | no |
| L8.3 | fmt-cx pointer type argument | pointer syntax drifts | — | formatter.cpp, tests/test_fmt_cx.py | pointer type argument round-trips and second format is unchanged | — | low | no |
| L11.4 | Run the agent pack on clynx-packages → veyl → rhift → vortex-crux (→ ProjectThoth only if requested); each run's misses fix guide/fix-its before the next | proof of migration | D7.8 | — | Pin revisions and save edits, remaining IDs and passing build and test logs per consumer. Repeat failed steps after guide or tooling fixes | L11.1, L11.2, L11.3 | med | — |

## 11. Long term

| Id | What | Condition |
|---|---|---|
| L-SH | Self-hosting: one deliberate port of the C++ frontend to Clynx from tag `frontend-cx-final` | after the language is frozen (spec stable, L phase done) |
| D1.6 | Keep generators experimental (LD-030) | reconsider stabilization only when L10.10 streams can share their implementation |
| — | `async drop fn` | only on G5.1 evidence after `defer await` |

## 12. Critical path

```
L0.4 → L0.1 → L0.2 → L0.3
L0.4 → (L1.1, L3.7, LC2)
L0.4 + L1.3 → L3.3 → L11.2
L1.3 → L10.0 → L10.0b
L4.1 → L4.2 → (L4.2b, L4.3, L4.4) → L-OWN.8 → L4.9
L-OWN.1 + LC4a → L-OWN.5 → L-OWN.6 (gate: L4.1 counters)
LC1a + L0.4 → LC1 → LC3 → LC4a → L-DX.6
LC1 + LC2 → LC5
LC4a + LC5 → LC4 → LC8
L7.3 → (L7.8, L7.4, L7.9, L7.10, L7.5)
L10.0 → L10.6a
L7.7 + L10.4 → L10.5 → (L10.6b, L10.6c)
L10.6a + L10.6b + L10.6c → L10.7 → L10.8
```

Phase 1 is active. Migration fixes (L11.2) need structured diagnostics (L3.3).
Keep the feature inventory (L2.3) and executable manual examples (L6.2) current as the language changes.
The dependency column controls ordering within each phase. Where the ledger requests evidence, collect it before expanding the approved scope.
