# Agni language simplification roadmap

> Status — accepted. Reviewed at `89336185a`.
> Each row records its own progress.

Plan of 2026-12-11, updated on 2026-12-12. It combines the L section of `agni-packages/ROADMAP.md` with tasks proposed
by the eight investigator notes (A1–A8 = `lang-review/01..08-*.md`). The lead copies accepted rows into the master
roadmap; this file is the detailed task source. Design: [language-simplification-design.md](language-simplification-design.md)
(D-refs), [structural-capabilities.md](structural-capabilities.md) (SC-refs). Choices: [matrix](language-decision-matrix.md),
[ledger](language-decision-ledger.md). Audit: [language-simplicity-audit.md](language-simplicity-audit.md).

For phase goals, a test plan, the decision map and the evidence to pass on, start with
the [language handoff](language-handoff.md). Row IDs match the L checkboxes in the
[ecosystem roadmap](https://github.com/willramanand/agni-packages/blob/master/ROADMAP.md).
Keep the gate in each row when recording a result.

## 1. Rules for every row

Each row below inherits these requirements; a row's own cells add to them.

| Requirement | Content |
|---|---|
| Approval | The dated ledger defines approved scope. LD-030 through LD-041 have approved directions. A prototype or measurement decision leaves final semantics and specification edits unapproved |
| Design note | multi-file rows get `docs/architecture/<feature>.md` (problem, approach, file map, verification) before code |
| Regression test | each fix ships a test shown failing on the old compiler |
| Compatibility | For a breaking language change, start L11.1 with that change even during phase 0. Require a migration guide entry (L11.1) + fix-it if mechanical (L11.2) + migrate-on-change sweep of std, agni-packages, cairn main in the same phase. "Mig" column = yes/no |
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
| L0.4 | Done. Changes through `8747b17a8` retired the Agni frontend, bootstrap, `--frontend`, parity tools and self-hosting docs. Preserved `frontend-cx-final` at `16a3fbaf5`. | The original 550 cases matched. A scan of 841 files found 18 stale `closure_outer` cases fixed in `6258f654e` | D7, A6 §4.2 | parser, driver, CMake, tests | C++ tests cover p01–p04, cross-module views and incremental changes. Windows saw no new reproducible failures. Clean builds took 77.18 s before and 36.67 s after, one sample each | historical tag | high | yes |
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

The [A7 replay](diagnostic-replay.md) passed `--require-complete` on Windows
(`4cd9dd800`) and Ubuntu (`5e467e721`). Both `check` and `build` reported the
same 17 errors across 16 programs. All 17 met the criteria. In p02, moving
the discarded owner requires judgment and leaves a separate E0203 error.
Only p14 has a mechanical repair. The editor asks the user to confirm the
missing import because another module could define the same name.

Through `bd2f9c660`, rich output and explicit `--diagnostic-style=plain`
show origins and advice. The editor distinguishes a missing proof from a
rule violation. Hover and `agni explain` share tested examples for E0202,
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
report for [the unsafe call](../../tests/ergonomics/scenarios/s25_custom_allocator/fail_unsafe_fn_body.agni)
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
| L6.7 | Done. Spec adopted in [Agni_Language_Spec.md](../Agni_Language_Spec.md) §§1, 17 (`5cdeafae0`, `3e69efd0f`, [spec-adoption-draft.md](spec-adoption-draft.md)) after `da9038380` evaluation and `917ea7839` Windows F4 trial; quiet-host F4 1% edit-budget rerun tracked as Hardening Debt (`HD-004`/`HD-010`) | Later changes depend on the Complexity and Inference Principle and the Inference-Publication Rule | D §0.2–0.3, D3.1 | spec | Borrow-heavy F4 budget (-0.72% wall) passed; user approved & adopted in spec; quiet-host F4 1% edit rerun tracked in `HD-004`/`HD-010` | — | low | no |
| L11.1 | Ongoing. [Migration guide](../migration/language.md) updated through `1b3d87820`/`bb41145ae` (Phase 0–7 break docs incl. `LC3`, `LC6`, `L7.12`, `L7.10`, `L5.6`, `L7.1`, `L7.5`, `L10.3`, `L10.9`, `L7.7` lazy-`defer` warning); post-audit `L11.4` consumer sweep repairs remain open | Breaking changes require migration guidance | D7.8 | docs/migration | Record each break with its ID, revision, reason, old and new examples, search pattern, rewrite, diagnostic and verification | — | low | — |
| L11.2 | Done. `a894cb266` and `4b1ee2b99` implement `agni fix --migrate <id>` and `--migrate all`, JSON `migration_id`, dry-run preview default, and multi-hunk/stale rejection ([migrate-fixit-engine.md](migrate-fixit-engine.md)) | mechanical migration for users + agents | D7.8 | fix-it engine (needs L3.3 `fixes[]`) | `migrate-fixit` and `lc4a-containers` CTests pass; stale/overlapping edits rejected without partial writes | L3.3 | med | — |
| L11.3 | Partial (deps: `L11.1` ongoing). `6b87717eb` authored [AGENT-BRIEF.md](../migration/AGENT-BRIEF.md) and ran the `packages/syn` dry-run pilot, and `5c165ac13` completed Phase 0–7 migration guide sync; final sign-off awaits `L11.4` consumer trials and `L11.1` closure | user decision | D7.8 | docs | Dry run on `packages/syn` recorded at `6b87717eb`; final sign-off gated on `L11.1` closure after `L11.4` | L11.1, L11.2 | low | — |
| L3.3 | Done. Structured JSON 1.2 (`dcb6ccf7b`, `f4c476098`, `0db768956`), origins, reviewed/mechanical `fixes[]`, `diagnostics-a7` (15/15 probes, 0 below 8/10 after retiring `p17` `E0212` in L-OWN.7), and `diagnostics-parity` (112 cases `--full` across 5 modes including `e4bf6a639`) | A7 §3 found no notes or fixes on its probes and 43 editor message or code matches | D7.2 | diagnostic_render.cpp, checkers, lsp/features_actions.cpp | `diagnostics-a7`, `diagnostics-parity` (default + `--full` 112 cases, 993 requests), `diagnostic-registry` pass at `0db768956` / `e4bf6a639` | L1.3, L0.4 | med | no |
| L2.3 | Done. The [feature inventory](feature-inventory.md) in [features.toml](../../features.toml) maps compiler stages, snapshots, LSP, diagnostics and tests. It generates capability schema 2.0 for both tools, the README table and the spec appendix (`4e752f1ad`, `405cd3e72`). Generators remain experimental | A7 §5 found at least 11 inaccurate entries in the earlier report | D7.3 | features.toml, scripts/gen_features.py, tests/test_features.py | Windows and Ubuntu each passed 110 positive cases and 77 negative cases with the exact expected diagnostic | L6.2 | low | yes |
| L6.2 | Done through `113217fe9`. Corrections cover `i128`, `ArrayList` transfer, return sources, default methods, `map_error`, destructors, planned `@codegen::naked`, README claims, stages, UTF-8 headings, allocator requirements and UUID linking | A7 §5.1–5.2, A2 §5, A8 B6/B7, A5 §8 | D7 | spec, manual, README | The manual build fails if a marked restriction lacks a matching example, the example compiles or the code differs | — | low | no |
| L6.5 | Done through `da4baaec1`. The [decision index](../ledger.md) resolves all 1,120 cited IDs among 1,123 entries. The [history](../history.md) pins 62 original documents. All 80 architecture documents state their status and review revision | The documentation consolidation removed the original design records from the working tree | D7.6 | scripts/check_rationale.py, scripts/check_doc_links.py | Offline Fast tests found no broken Markdown links or unresolved decisions. The history check also verified the pinned sources | L2.3 | low | no |
| L6.6 | Done. `e98127ba4` and `e16da0495` standardized canonical `Agni` naming across CLI, compiler, daemon, LSP, JSON schemas, env vars, and cache dirs while documenting and testing legacy `Crux` aliases ([agni-naming-sweep.md](agni-naming-sweep.md)) | A7 §6 | D7.7 | strings, CMake | Both tools, help, errors, JSON, env vars, cache paths, and legacy aliases pass regression suites | L0.4 | low | yes |
| LC1 | Done. `f6a21d371` and `8275a451a` unified `caps()`, per-property capability graph, generic formulas, and snapshot hydration ([capability-derivation.md](capability-derivation.md)) | Separate traversals can repeat work or disagree (A3 §2) | SC §5 | `src/capabilities.def`, `src/capability_graph.cpp`, `src/checker.cpp`, `src/crux.hpp`, `src/std_snapshot.cpp` | Snapshot parity, recursive bounds, and linear p06 checks pass | LC1a, L0.4 | med | no |
| LC3 | Done. `fe9415c29`, `4d4af234c`, and `9333f7212` shipped `impl not X`, `W0930` redundant-`impl unsafe` lint, phantom migrations, and unconditional LC3 enforcement ([capability-optout-and-promises.md](capability-optout-and-promises.md)) | A3 C2, p04 | SC §4 | parser, checker, std files listed in SC §1 | `impl not Share` + `T: Share` produces E0863; `W0930` enforced cleanly across std | LC1 | low | yes |
| LC4a | Done. `e0c59d1b2`, `28370e375`, `0424dc136`, and `8e1c23815` completed the unsafe container and erased-owner audit with `ResponseBody` `Transfer` wrappers and `Mutex`-guarded SQL seams ([unsafe-container-audit.md](unsafe-container-audit.md)) | A3 p04/p07, D2.2 | SC §9 | stdlib/std, checker.cpp, tests/test_compiler.py | `lc4a-containers` CTest covers positive/negative owners and exact drop counts | LC3 | high | no |
| LC6 | Done. `fe9415c29`, `4d4af234c`, and `9333f7212` enforced opt-in public `impl Copy`/`impl Plain` and conditional generic promises while retaining private inference ([capability-optout-and-promises.md](capability-optout-and-promises.md)) | A3 C1, LD-041 | SC §2, D1.1 | checker.cpp, interface_text 33545 | Invalid promises rejected at declarations; private fields inferred cleanly; stdlib migrated | LC1 | med | yes |
| L7.12 | Done. `0e2b7b592` and `4ebee29a5` consolidated `pub(std)` to `pub(pkg)`, unreserved `public`/`spawn`/`tasks`, moved `inline`/`noinline` to `@codegen::*`, and auto-loaded lang items for constructs (`gen fn`, `size_of`) | A7 §7 #8–9 | D1.5 | parser.cpp:30, std | `l7-12-surface` CTest and stdlib migration checks pass | L3.3, LC2 | med | yes |

## 5. Phase 2 — ownership and borrowing ergonomics

Gate: vortex + std + packages build after sweeps; borrow-work counter within budget.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L-OWN.3 | Done. `d3f1f40b8` and `c26387f29` canonicalized implicit `&mut` place reborrow to `&mut *place` and deleted 38 std/package workarounds ([borrowing-reborrow-and-temporaries.md](borrowing-reborrow-and-temporaries.md)) | probe `ownership/p05` | D2.6 | borrowing.cpp 6357–6420, checker | Place reborrow accepts disjoint fields and conflicts with E0202; compiler tests pass | L0.4 | low | no |
| L-OWN.4 | Done. `d3f1f40b8` (`L-OWN.4a`) and `ebc7f3fe7` (`L-OWN.4b`) implemented same-full-expression temporaries and rvalue field temporary places ([borrowing-reborrow-and-temporaries.md](borrowing-reborrow-and-temporaries.md)) | probe `ownership/p06` | D2.6 | borrowing.cpp 4960, 5244, 6115 | t1/t12/t14 accept; escaping views rejected with E0902/E0204; destructor drop order verified | L0.4 | med | no |
| L-DX.1 | Done. `ebc7f3fe7` implemented `&mut T → &T` shared reborrow coercion at known non-generic expected types; write-while-shared rejected (`E0202`) | vortex `&*` 774 | D2.4 | checker.cpp `coerce` ~13930; spec §6 | `s26` `fail_*` reborrow variants compile cleanly (`49/49` scenarios) and write-while-shared fails `E0202` | — | low | no |
| L-DX.2 | Done through `343007053`. [Return moves](return-moves.md) cover owned bindings and fields, including by-value `self`, arrow results, built-in `ok` and `err` payloads and selected `if` and `match` values | 3,110 direct return candidates (audit §3) | D2.5, revised LD-031 | checker, spec, manual, migration guide | Tests cover remaining-field drops, deferred reads, loans, closures, coercions, forced instances and editor diagnostics. Ordinary calls retain their move checks | L0.1 | low | optional |
| L-OWN.5 | Done. `fb1acb7dd`, `1a6b39cdd`, `b18bae8d2`, `292b567d3`, `5514bff1a`, and `bee25c23d` implemented instance-level borrowedness (`compute_instance_borrows`), retained `ref` on public literal-loan types, opaque/raw-pointer template views, and merged `BufReader<ref R: Read>` ([ownership-ergonomics-and-deref.md](ownership-ergonomics-and-deref.md)) | probes p09 r1–r3; twins | D2.1 | checker `contains_borrow`, E0207 sites, borrowing.cpp ref-struct paths | `l-own-5-borrowedness` CTest passes (`Wrap<u32>` owned, `Wrap<&u32>` `E0207`, `ErasedOp`/`MixedView` kept borrowed) | L-OWN.1, LC4a | med | yes |
| L-OWN.6 | Done. `1a6b39cdd`, `b18bae8d2`, `292b567d3`, `e4c30498b`, `5514bff1a`, and `bee25c23d` implemented `<ref T>` borrowed parameters and `Owned` bound (`LD-017`) with transitive concrete deferred validation and Vortex `borrow_work` A/B verification ([ownership-ergonomics-and-deref.md](ownership-ergonomics-and-deref.md)) | ~590 `<ref T>`; user-unfixable E0204 | D2.2 | checker instantiate_type, bounds, borrowing.cpp generic-body rules, std | `l-own-6-borrowed-generics` CTest passes; true before/after Vortex A/B `a7c242274` → `b18bae8d2` (`borrow_work = 21,036,625`, `borrow_runs = 90,617`, `+0.0000%`, `<= +5%`; later Phase 2/6 work brings `dd759619a` `recheck_off` to `24,116,719`) | L-OWN.5, L4.1, LC4a | **high** | yes |
| L-OWN.7 | Done. `4d82ff8d9`, `9b7ad931f`, `a7137a69f`, and `e0f57f6cd` added `W0933` redundant-`from` lint + fix-it and union default for ≥2 borrowed inputs (retiring `E0212`) | 527 bare `from self`; 528 elidable | D2.3 | checker, lint | `l-own-7-from-lint` and `l-own-7-union-default` CTests pass; narrower explicit origins release unrelated inputs | L3.3 | low | yes |
| L-DX.7 | Done. `7d1bf3674`, `3bec52266`, `0e2a4e71c`, `ef2cab1bf`, and `5c165ac13` implemented exclusive `for` yielding `&mut` and `Iterator` generic defaults in `stdlib/std/iter.agni`; `s08`/`s18`/`s22` scenario `main.agni` pass while `s08/fail_iter_mut_slice.agni` (`E0414` `filter fn(&i32)` vs `FnMut(&&i32)`), `s18/fail_first_try.agni` (`E0102` shared `split_at_mut`), and `s22/fail_first_try.agni` (`E0110` legacy `HashMap` import) retain their negative expectations | A8 C7 | D2.7 | checker for-loop, std/iter.agni | `l-dx-7-l7-2-stdlib` (`4/4`), `l-dx-7-exclusive-for` (`3/3`), and `ergonomics-scenarios` (`49/49`) pass; shared `Slice<T>` writes rejected (`E0414`/`E0102`) | L-OWN.6 | med | yes |
| L-DX.8 | Done. `ebc7f3fe7`, `f60fae474`, and `aa08f632a` implemented receiver-driven method lookup via the receiver's defining module and relocated `StringView` methods | A8 C9 | D2.9 | checker `find_method` | s04 passes without `import std::string`; ambiguity and template interface lookups tested | L7.12 | med | no |
| L7.2 | Done. `7d1bf3674`, `3bec52266`, `0e2a4e71c`, `ef2cab1bf`, and `5c165ac13` implemented `Deref`/`DerefMut` receiver method lookup and field access (matching `Target` enforced, own methods win, `W0936` `shadow.deref-member` lint, ambiguous candidates rejected, no auto-`.lock()`, LSP hover deref step) and registered `l7-2-deref` CTest | `.get()` chains (A8 C8) | D2.9 | checker.cpp, stdlib/std/ops.agni, LSP navigation | `l7-2-deref` (`5/5`) and `l-dx-7-l7-2-stdlib` (`4/4`) CTests pass | — | med | no |

## 6. Phase 3 — incremental semantic architecture

Gate: clean == incremental on vortex, classic and incremental_fuzz at every step.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L4.2 | Done. `50b4fc5ab`, `826a4d3cf`, `e08ece642`, and `a6b621128` implemented summary v4 `fx` effect logs, fail-closed replay, tamper rejection, and `--verify-incremental` ([effect-replay.md](effect-replay.md)) | taint: vortex 1,500/1,512 units, borrow work 98.1% of cold | D3.2 | checker.cpp, summary.hpp/.cpp, borrowing.cpp | `l4-2-effect-replay` CTest passes; corrupt `fx` rejected (`SummaryStale`) | L4.1 | med | no |
| L4.2b | Done. `896ebf0e9` and `aec89fb71` implemented bounded partition and instance placement memoization keyed by unit effect multiset ([partition-memo.md](partition-memo.md)); quiet-host timing rerun tracked in `HD-004`/`HD-010` | partition took 835 ms of 4,941 ms in the Linux sample (audit §3) | D3.3 | codegen/cgu.cpp, instances.cpp, main.cpp:2920 | `l4-2b-partition-memo` CTest passes with identical placement and output; quiet-host partition timing rerun in `HD-004`/`HD-010` | L4.2 | med | no |
| L4.3 | Done. `8446c19fb`, `55b983f61`, `f4c476098`, `6f1bdb8c0`, `da4e1e509`, `5514bff1a`, `9c27d8fad`, and `dd759619a` implemented default-on bounded instance verdict cache with 6-axis dependency keys, async verdict reuse, and `borrow_work` accounting ([incremental-semantic-architecture.md](incremental-semantic-architecture.md)) | next cost after taint | D3.3 | instances.cpp, borrowing.cpp, checker instance clone path | `l4-3-instance-verdict-cache` CTest passes (`0` stdlib `impl` invalidations, `310/310` `.iver` warm reuse + `.pmem` hits); F30 cold Vortex A/B `borrow_work` `24,116,719` → `28,998,544` (`+20.24%`), `borrow_runs` `124,189` → `157,014` (`+26.43%`); **keep default-on** (cold cost amortized on warm builds; `CRUX_INTERNAL_RECHECK_INSTANCES=off` kill switch retained) | L4.2, L-OWN.1 | med | no |
| L4.4 | Done. `a84c4a7b0`, `f4c476098`, `6f1bdb8c0`, `08abcaff0`, and `79c8f84ec` implemented split surface hashes (decl/layout/borrow-export/inline) and transitive inline cutoff ([incremental-semantic-architecture.md](incremental-semantic-architecture.md)) | early cutoff (A6 §2.2) | D3.3 | checker.cpp 33545–34440, build_cache.cpp | `l4-4-split-surface` CTest passes across cold, warm, edit, and restore checks | L4.2 | med | no |
| L-OWN.8 | Done. `f4c476098`, `6f1bdb8c0`, `08abcaff0`, and `79c8f84ec` extracted `resolve_call_receiver_view`, added package-scoped receiver views, cross-pkg fix-its, and hover/api-diff support | 0 published views; location-dependent acceptance | D2.8 | borrowing.cpp helper, summary, LSP | `l-own-8-receiver-view` CTest passes (`same_package` vs cross-package fix-it and incremental invalidation) | L4.4, L0.4 | med | no |
| L4.5 | Done. `abbc8590b`, `0982deaa8`, and `df488548e` implemented zero-rehash clean no-op validation, unordered manifest merging, and `Timings::json` worker memory sampling ([incremental-manifest-metadata.md](incremental-manifest-metadata.md)) | no-op spends 138 of 146 ms validating manifest at 1M lines | D3.3 | noop.cpp, manifest | `l4-5-manifest` and `perf-gate` CTests pass; zero streamed bytes on clean stat-index hit | L4.1 | low | no |
| L4.6 | Done. `ea789e8f6` and `606cb7941` diagnosed and fixed the `sqluuid` warm snapshot miss while enforcing incomplete fixup refusal ([sqluuid-snapshot-hit.md](sqluuid-snapshot-hit.md)) | A5 §1.4, 153 modules | D5 | std_snapshot.cpp:5929–5967, 6281–6312, tests | `l4-6-sqluuid-snapshot` CTest passes (`std_snapshot_hit=1`, parity with snapshot off) | L4.1 | med | no |
| L4.7 | Done. `aa37d6d98`, `209630bf3`, and `32b3c021e` implemented loop-hot cross-unit copies (`A4`), per-fn copy keys (`A5`), and `--lto=full` (`A6`); A7 functional gate passes ([xpkg-inline.md](xpkg-inline.md#L176)), quiet-host C1/C3 benchmark re-measurement deferred to Hardening (`HD-004`/`HD-010`) | avoid repeated cross-package codegen work | [inline plan](xpkg-inline.md) | use its implementation map and preserve producer fingerprints | `l4-7-xpkg-inline` and A7 functional gate pass; quiet-host C1/C3 `benchmark_builds.py` deferred to `HD-004`/`HD-010` | earlier inline stages | med | no |
| L4.8 | Open (deferred to Hardening Phase `HD-004`/`HD-010`). Quiet-host Windows baseline incl. 1,570-object link and O2 private edit + link-only profile not yet measured on an uncontended host (no quiet-host numbers fabricated) | contended-host numbers unusable (A6 §1.4) | D3.3 | bench scripts | Deferred to quiet-host Hardening Phase (`HD-004`/`HD-010`) to measure 400 ms edit target and 1,570-object link without parallel lane contention | L4.1 | low | no |
| L4.9 | Done. `e33ad52a5`, `74ee3d588`, `35bf90aa0`, `d86a5d543`, `069cc67f8`, `eb4c771f9`, and `11d801304` implemented generalized per-package `.cxpkgmod` checked snapshots with transactional rollback ([incremental-semantic-architecture.md](incremental-semantic-architecture.md)); `.cxpkgmod` hydration on `http3` (`OrderedMap`) tracked separately in Hardening | end state: edit checks only edited package | D3.3 | std_snapshot.cpp generalised | `l4-9-pkg-snapshot` (`4/4` CTests incl. `test_pkg_snapshot_parametric_entry_methods_and_tuples`) passes (`11d801304`) | L4.2, L4.2b, L4.3, L4.4, L-OWN.8 | high (schema) | no |
| L4.10 | Done. `692becb77`, `c46021f82`, `fcb5f90ff`, `c8e29f3ca`, and `650a5316a` implemented parallel speculative body checking via `BodyResult` with deterministic merge and snapshot/vector rollback | cold `.bodies` scaling | D3.3 | `Phases::bodies` | Parallel vs single-worker parity and rollback tests pass | L4.2 | med (threading) | no |
| L1.4 | Done. `438388835` and `357a15a37` implemented `--emit-deps` depfile output covering opened inputs ([emit-deps.md](emit-deps.md)) | external build systems; ID closure check | D3.3 | main.cpp, noop.cpp | `l1-4-emit-deps` CTest passes | L1.1 | low | no |
| L0.4-daemon | Done. `d73564b56`, `376f892aa`, and `e4bf6a639` restored daemon parsed-AST reuse via bounded C++ codec (`ast_codec_version = 2`, preserving `ConformanceDecl.negated` and `statement_span`, [daemon-ast-codec.md](daemon-ast-codec.md)) | Retirement removed the old codec | L0.4 | daemon, parser, codec tests | `l0-4-daemon-ast` and `crux-ast-codec-tests` pass; malformed/truncated records rejected | L0.4 | high | no |

## 7. Phase 4 — callables and resource management

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L7.3 | Done. `21419e6f4` and `17d99c1ec` implemented contextual closure typing and bare `Fn`/`FnMut` parameter sugar ([contextual-closure-typing.md](contextual-closure-typing.md)); optional stdlib closure-annotation drop sweep (`>= 80%`) and quiet-host `<= 1%` Vortex edit timing rerun remain deferred to Hardening | 504/681 written returns; >85% have context | D4.1 | parser.cpp closure_literal, checker call-arg inference order | Each context kind, generic `=>` result, B3 regression, and reordered-call errors verified (`LD-032`); closure-annotation sweep & Vortex `<= 1%` timing deferred to Hardening | L3.7 | med | no |
| L7.8 | Done. `5189caade` and `8852dc75e` implemented move-capture inference in owning contexts and `E0201` diagnostics | capture lists 100% `move` | D4.3 | checker `scan_closure` | `l7-8-l7-11-ldx4` CTest passes | L7.3 | low-med | no |
| L7.4 | Done. `2b0c1e7db` and `eddd75513` implemented scoped `&mut FnOnce [+ Transfer]` and deleted `erase_borrowed_once` ([fnonce-and-lazy-defer.md](fnonce-and-lazy-defer.md)) | only unsafe closure eraser in std | D4.3 | checker call-interface conformance, lowering vtable `call_once` + drop flag | Zero/one/two (`E0201`), caller drop, and cross-thread tests pass | L7.3 | med | no |
| L-DX.4 | Done. `5189caade` and `8852dc75e` implemented capture-free `own Fn` with null env and zero allocations | dummy captures in weft | D4.3 | checker `boxed_closure`, `owned_closure_coercion` | `s11` variants and `l7-8-l7-11-ldx4` CTest pass with 0 allocs | — | low | no |
| L7.9 | Done. `bb4c40765`, `2bf34ded7`, `69cb4d7d6`, and `87beeae23` added generic fn values, generic non-header `export C fn`, and `std::ffi::callback` | per-type hand trampolines | D4.3 | checker, lowering, symbol naming | `l7-9-ffi-callback` CTest passes | L7.3 | med | no |
| L7.10 | Done. `a3082ed18`, `7d57ae884`, `69cb4d7d6`, and `ff5a4c5b5` added callable `fails`, `W0934`/`W0935` lints, and `ArrayList.retain`/`sort_by` updates | A2 §4 #9 | D4.3 | parser, lint, std | `l7-10-callable-hygiene` and `l7-10-callable-fails` CTests pass | L7.3 | low | yes |
| L7.7 | Done. `2b0c1e7db` and `bb083dc06` implemented lazy `defer` checked and emitted on exit edges ([fnonce-and-lazy-defer.md](fnonce-and-lazy-defer.md)) | `defer b.flush(); b.push(4);` E0202; 0 uses in std/packages/vortex | D4.2 | spec §9, parser, borrowing.cpp exit edges, lowering | X6 shape accepted, control transfers rejected, unhandled results rejected | L3.3 | med | yes |
| L7.11 | Done. `5189caade` and `8852dc75e` implemented module-scoped `consume self;` skipping only outer destructor while cleaning fields once | linear commit idiom needs destructuring today | D4.5 | parser, checker | `l7-8-l7-11-ldx4` CTest verifies field drops, rollback, and invalid receiver/unconsumed linear rejections | — | low | no |
| L-DX.3 | Done. `9146a6abc`, `12c187ddf`, `443163625`, `b58f6d0a1`, and `6f313d2b7` implemented opt-in derived `Eq`/`Hash`/`Order` via `const for` defaults and removed std privilege | 52 hand impls; std-only privilege (checker 30083) | D1.3 | std/ops.agni, checker | `l-dx-3-derived-ops` CTest and `probe_enum_eq.agni` pass | LC2 | med | no |
| L-DX.6 | Done. `2e6ea3a1c`, `da4e1e509`, and `4507a489b` implemented `own I` owned interface objects and `std::any` ([erased-owned-interfaces-and-any.md](erased-owned-interfaces-and-any.md)) | weft di.agni unsafe | D2.9 | checker 5439, lowering vtable, std/any.agni | `l-dx-6-own-interface-any` CTest covers downcast success/failure drops and `Transfer` handoffs | LC4a | **high** | no |
| L7.6 | Done. `181eec0f1`, `ff9bca7e1`, and `ff5a4c5b5` added design §8 trace matrix tests, teaching tables, and LSP ownership hovers ([cleanup-matrix-and-lsp-hovers.md](cleanup-matrix-and-lsp-hovers.md)) | A2, A7 8.5 | D7.4, §8 | manual, lsp/features_navigation.cpp | Cleanup trace tests and LSP ownership hover tests pass | L3.3, L-OWN.8 | med | no |
| LD-035 | Done. `bb898754a`, `9d045aef7`, and `376f892aa` made `BufWriter` linear with recoverable `finish` / `abort` and no implicit retry ([linear-bufwriter.md](linear-bufwriter.md)) | LD-035, current drop ignores flush failure | D4.6 | stdlib/std/io/buffered.agni, tests | `ld035-bufwriter` CTest tests short writes, failures, single tail retry, and cancellation rollback | L10.0b | high | yes |

## 8. Phase 5 — std consolidation

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L5.0 | Done. `5e6920582` and `b96b6dff7` implemented `fast_x64` per-function COMDAT sections with `/OPT:REF`/`--gc-sections` and BigObj support ([fast-x64-comdat.md](fast-x64-comdat.md)) | single `.text`; `Uuid.nil()` O0 = 1.23 MB, links bcrypt | D5 | codegen/fast_x64.cpp ~3305/6255, main.cpp ~4211 | `l5-0-comdat` CTest passes (`Uuid.nil()` under size budget, no bcrypt import) | — | med (COFF section limits) | no |
| L5.1a | Done. `7f4c1bb96` and `b58f6d0a1` converted std to leaf imports, split `crypto::kdf` & `std::sys::wall`, and added `W0922` lint ([std-import-hygiene.md](std-import-hygiene.md)) | 37% via facades | D5 | 239 std files, sql/pg/auth.agni:18 | `l5-1a-import-hygiene` CTest passes (`uuid` ≤ 26 modules incl. L-DX.3 `std::meta`, 0 std facade imports) | — | low | no |
| L5.1b | Done. `e55cec335` and `376f892aa` derived vendor demand from reached externs + `@link::library` and removed hardcoded tables ([link-demand.md](link-demand.md)) | hardcoded vendor tables | D5, SC §7 D | reachability.cpp, sys/vendor | `l5-1b-link-demand` CTest passes cleanly | — | low | no |
| L5.2 | Done. `11f7445af` and `743e78f5b` implemented bounded export index and snapshot v18 ([export-index.md](export-index.md)) | full-closure loader (modules.cpp ~1668) | D5 | summaries, std_snapshot.cpp, modules.cpp follow/visit | `l5-2-export-index` CTest passes (`sqluuid` module bound & coherence fixtures) | L5.1a, L4.6 | med | no |
| L5.3 | Done. `5a46cc536`, `a04be7b4b`, and `e1344f33e` implemented declaration-only std body skipping ([decl-only-std-loading.md](decl-only-std-loading.md)) | — | D5 | loader | `l5-3-decl-only-std` CTest passes | L5.2 | med | no |
| L5.4 | Done. `d8e83be3c`, `a28c0d71a`, and `209630bf3` added derived contract cards in doc/LSP hover and `--check-conventions` ([derived-contract-cards.md](derived-contract-cards.md), `LD-040`) | 139 prose panic mentions, 0 tags | D5 | doc generator, reachability | `l5-4-contract-cards` CTest passes | — | low | no |
| L5.5 | Done. `f4aebec4e`, `d209485ea`, and `a3082ed18` completed the std naming sweep and migration entries ([std-naming-sweep.md](std-naming-sweep.md)) | A5 §3 | D5 | std | `l5-5-naming` CTest and std suite pass | L5.4 | low (wide churn) | yes |
| L5.6 | Done. `09e52ddf8` unified `BufRead`/`Flush` stream interfaces, removed `SqlCancel`/`Async*Result`, and deduplicated shared helpers ([std-consolidation.md](std-consolidation.md)) | A5 §3.2 | D5 | std | Unique definitions verified and stream round-trip tests pass | L7.1, L7.5 | med | yes |
| L7.1 | Done. `af9e6f286` and `6b87717eb` added `StringView impl Eq, Order, Hash` and removed duplicate `same_sv` helpers | probe `stdlib/sveq` E0102 | D5 | std | `stringview-eq` CTest verifies equality, prefix ordering, Unicode, and hashing | — | low | yes |
| L7.5 | Done. `d778d1f58` added sealed `Result` methods and cause-preserving adapters (`map_err`, `or_err`, `ok`, `err`, `is_ok`, `is_err`, `unwrap_or`, `unwrap_or_else`) | 49% of mapping arms drop the cause | D4.4 | parser.cpp:5556, std/result.agni | Adapter and `try` + `map_err` chain tests pass | L7.3 | low | yes |
| LD-033 | Done. `791453392` and `08e4e2065` added opt-in `--error-traces` with zero-cost trace-off codegen ([error-return-traces.md](error-return-traces.md)) | reconcile the trace promise with observed behavior | D4.4 | compiler options, lowering, runtime | `ld033-error-trace` CTest verifies trace propagation and identical off-path codegen | L1.1 | med | no |
| LD-034 | Done. `d778d1f58` measured nested `match` reduction before/after `L7.5` across std, scenarios, and `agni-packages` and recorded deferral evidence ([let-else-measurement.md](let-else-measurement.md)) | avoid redundant syntax | D4.4 | std and consumer scenarios A8 | Published corpus measurements (-34.7% std, -18.2% packages) confirming diverging-else constraints | L7.5 | low | no |
| LD-039 | Done. `f4f03f44e` and `da4e1e509` verified escape boundaries across propagation, `wraps`, temporaries, and async suspension ([borrowed-errors.md](borrowed-errors.md)) | avoid escaping payloads | D4.4 | checker.cpp, borrowing.cpp, async_transform.cpp, tests | Negative and positive controls pass across all four boundaries | loan and async test coverage | high | no |
| LC5 | Done. `e9c2abe06`, `520b751cc`, and `8b2be8fcf` replaced table checks with sealed `Region`, `NoDrop`, `StableList`, `Unique<T>`, scope, and foreign-symbol contracts ([sealed-contracts.md](sealed-contracts.md)) | fresh_loan etc. keyed by fn names (A3 C10) | SC §6 | checker, std/memory | `lc5-sealed-contracts` CTest passes positive/negative custom pool and invariant checks | LC2, LC1 | med | yes |
| L5.7 | Done. `5dc65045c`, `8f8fab6ad`, `4ba768bb0`, `42434e77b`, and `4bddd9fd9` kept HTTP and SQL core/pool in std (`LD-038`) and extracted drivers, QUIC/H3, SMTP, `validate`, and `jobs` to `agni-packages` ([std-driver-extraction.md](std-driver-extraction.md)) | A5 §4, LD-038 | D5 | stdlib/std, agni-packages/packages | `l5-7-driver-decoupling` and migrated `jobs`/`quic`/`sql_wire` tests in `tests/test_compiler.py` (`4bddd9fd9`) pass | sql-split, L5.1b | high | yes |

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
| L10.1 | Done. `bc20a001b` and `b12f55e10` added E0901 async diagnostics and recursion hints ([async-diagnostics-and-backend-matrix.md](async-diagnostics-and-backend-matrix.md)) | E0003 today (p03/p05/p08) | D6.9 | parser, checker | `l10-1-async-diag` CTest passes | L1.3 | low | no |
| L10.2 | Done. `90b5f32af`, `97ac7711d`, and `5659bcffc` implemented parking `block_on` via OS futex/park, `block_on_spin`/`block_on_with`, and `ErrorKind.unsupported` on blocking leaves ([parking-block-on.md](parking-block-on.md)) | >1M polls in 500 ms (p11) | D6.2 | task.agni, thread.agni/sys futex, timer.agni, context.agni | `l10-2-block-on` CTest passes (`<= 3` polls, freestanding link; ASan stale-wake run deferred to Hardening) | — | low | yes |
| L10.3 | Done. `b240238d7` renamed `task::Context` → `task::Cx` and split `std::task::waker` ([task-cx-waker-split.md](task-cx-waker-split.md)) | naming (D1126); 05's `PollCx` not taken (LD-015) | D6.8 | std/task, consumers | `l10-3-task-cx` CTest passes with distinct cancellation `Context` | — | low | yes |
| L10.4 | Done. `00c9138f2`, `10d9de1ca`, `15350b8df`, `90374994f`, `32b3c021e`, `faa96a1ef`, `1a2021632`, `da497ccc5`, `03038aab0`, `8a3c9266b`, and `124cfeb53` implemented flow-based pinning (`pin`, `@task::fixed`, `E0211`, `Operation.poll(pin self)`, `spawn_in(pin slot)`) ([flow-based-pinning.md](flow-based-pinning.md)) | D1127 audit rows 8–13, 19 gaps (A4 C3) | D6.3 | parser, AST, new pass, std/task | `l10-4-pin-parser` and 31-test `l10-4-pinning-matrix` pass | L10.1, L10.3 | **high** (memory safety) | yes |
| L10.5 | Done. `72016213a` and `c7f90da6b` lifted `E0209` for pinned `async fn`, guaranteed reverse frame drop order, and enabled sync `defer` across `await` (async SQL `AtomicShared` wrapper lock cleanup deferred as a follow-up) | p02/p09/p18; frame borrows across await | D6.3 | async_transform.cpp:720–817, lowering/async.cpp:282 | `l10-5-async-borrow-defer` CTest passes | L10.4, L7.7 | **high** | yes |
| L10.6a | Done. `ede8f7fd7` added safe `join`, `join3`, `select`, and `Either` in `std::task` keeping repeated borrowed `select` restricted (`LD-036`) ([async-combinators.md](async-combinators.md)) | Replace unsafe app helpers | D6.4 | std/task | `l10-6a-combinators` CTest covers completion, losing borrow, cancellation, and ready peers | L10.0 | med | no |
| L10.6b | Done. `16994f04b`, `f01c822a7`, and `198e69b62` implemented `async let` children inside the frame with disjoint borrow checking and single-slot drops | Scoped children may borrow locals | D6.4 | parser, transform, std/task | `l10-6b-async-let` CTest covers disjoint borrows, E0202 conflicts, and `test_zero_extra_allocs_async_let` (`crux.alloc == []` via `--trace-resources`) | L10.5 | med | no |
| L10.6c | Done. `1ee34621e`, `63106eb94`, and `4d04e6c8e` implemented `Group`, `.Op` paths, `!Transfer` guards, and `LocalExecutor` O(ready) FIFO queue | Dynamic child counts need scoped completion | D6.4 | std/task, transform | `l10-6c-group-local` CTest passes | L10.5 | med | no |
| L10.7 | Done. `b30d7f55e` and `61e465033` implemented `Cx.scope`, `timeout`/`shield`/`cancel_scope`/`checkpoint`/`yield_now`, and cancellation rollback traces | A4 C6 | D6.5 | std/task, context.agni | `l10-7-cancellation` CTest verifies rollback before poll, at suspension, and on expired shields | L10.6a, L10.6b, L10.6c | med | no |
| L10.8 | Done. `fbab99263`, `91d44d1b0`, `3e6c791d2`, and `020e639e3` implemented shielded `defer await;` and `AsyncTlsStream.close_notify` | A4 C7 | D6.7 | parser, transform | `l10-8-defer-await` and `l10-8-tls-close-notify` CTests pass | L7.7, L10.5, L10.7 | med | no |
| L10.9 | Done. `aa08f632a` and `8ad16bb7c` implemented `@task::not_across_await` `E0923` on mutex/rwlock/cell guards and `MainThread` tokens | p13 accepted | D6.6 | transform, std | `l10-9-not-across-await` CTest passes | L1.3 | low | yes |
| L10.10 | Done. `e775a9e89`, `dfea9c9e1`, `4a015e977`, `c4dd48b1b`, `c0b2be0a5`, and `df93757ae` prototyped lending `Fn`/`FnMut` (`LD-037`), interface `async fn` (`H.m.Op` + `ErasedOp`), async closures, `task::erased::boxed` recursion, and `async fn main`, keeping `async gen` `E0901` (`LD-030`) ([async-ergonomics-and-lending.md](async-ergonomics-and-lending.md)) | A4 C9 | D6.9 | parser, checker, std | `l10-10-parser` (`2/2`) and `l10-10-async-ergonomics` (`5/5`, incl. negative `FnOnce` lending check) pass | L10.6a, L10.6b, L10.6c | med | no |
| L10.11 | Done. `3c226e2d2` and `a9491b74d` implemented `blocking::Pool`, async DNS off executor, async channel/`Notify`/`jobs::Handle` ops, and `LocalExecutor.run_for` ([async-runtime-executor.md](async-runtime-executor.md)) | A4 C10 | D6.10 | std/task | `l10-11-runtime` CTest verifies off-thread DNS, wakeups, bounded ticks, and freestanding linkage | L10.2 | low | no |

## 10. Phase 7 — validation and hardening

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| LC4 | Done. `930bfb95e` and `e41371f85` enforced `/// SAFETY(<class>)` (`W0932`) and tagged 100% of active `stdlib/std` unsafe blocks and opt-ins ([safety-audit.md](safety-audit.md)) | 20% of blocks have SAFETY comments; MySql doc false | SC §9 | std, lint | `lc4-safety-lint` passes at `0` `W0932` across Windows, Linux, and macOS targets | LC3, LC4a, LC5 | low (volume) | no |
| LC7 | Done. `b21979ad2`, `dfbb491e2`, `8500f542f`, `eddd75513`, `cdf506489`, `e8e7f9791`, `893aac239`, and `8b2be8fcf` removed category-D std knowledge via `@runtime::hook`, `@link::library`, `const fn` constructors, and derived `Flags`/`Hash` ([stdlib-compiler-knowledge-audit.md](stdlib-compiler-knowledge-audit.md)) | 61 sites | SC §7 | modules.cpp, checker, build_cache.cpp:839–845, lowering/abi.cpp:691–695 | `lc7-d-bucket` and `lc7-const-constructors` CTests pass | LC2, L-DX.3, L5.1b | low | no |
| LC8 | Done. `45a4e15c1`, `eddd75513`, and `8b2be8fcf` made `InteriorMut<T>` conditionally `Transfer` (`T: Transfer`) and never `Share`, with explicit `impl not Transfer` on thread-affine types | Rust rule; intent rides on accident (p07) | D1.4 | checker / caps table | `lc8-interior-mut` CTest passes (`MainThread`/reactor rejected, `Cell<i32>` `Transfer` + `!Share`) | LC3, LC4 | med | yes |
| L9.3 | Done. `bc20a001b` added multi-backend N12 safety verification across fast x64 and LLVM backends | N12 | — | tests | `l9-3-backend-matrix` CTest passes | — | low | no |
| L9.5 | Done. `5cdeafae0` added `--deny-panic-from` and fallible C wrapper examples in [17-c-interop.md](../manual/17-c-interop.md) | N14 | — | manual ch17 | Manual chapter 17 examples verified under `manual` gates | — | low | no |
| L6.4 | Done. `357a15a37` and `df488548e` stabilized LSP generation accounting, versioned perf-gate schema (`0.2`, 48 keys), and logged a 20/20 streak ([gate-stability-and-schema-hardening.md](gate-stability-and-schema-hardening.md)) | — | — | tests | 20/20 streak (`lsp-incremental`, `perf-gate`, `perf-gate-tests`, `doc-links`) verified | — | low | no |
| L8.1 | Done. `bd4c159d9`, `d2d054169`, and `fb1acb7dd` implemented Part 1 (`check --target T --test`, `check --lint` & `lint` on `tests/`, formatter long-line wrapping, LF lockfiles) and Part 2 (`slice::eq` inference, `u8` ASCII import rules) ([tooling-and-formatter-ergonomics.md](tooling-and-formatter-ergonomics.md)) | papercuts | — | project_main.cpp, checker.cpp, formatter.cpp | `l8-1-papercuts` CTest covers Part 1 and Part 2 (`slice::eq`, `u8` ASCII) | — | low | no |
| L8.2 | Done. `1f74af1f1` and `e8594406c` measured `vortex-crux` (9,319 `discard`s, 49.3%–66.7% needless), `agni-packages`, and `std` before adding `W0928` needless-`discard` lint ([needless-discard-lint.md](needless-discard-lint.md)) | A8 §7 | D2.9 | lint | `l8-2-discard-lint` CTest preserves `E0301` and verifies `W0928` + silencers | — | low | no |
| L8.3 | Done. `438388835` and `357a15a37` fixed `fmt-cx` pointer type argument round-trip and idempotence | pointer syntax drifts | — | formatter.cpp, tests/test_fmt_cx.py | `fmt-cx` pointer type tests pass | — | low | no |
| L11.4 | In progress. Read-only diagnostic trial (`1a0106b8f`, [migration-agent-pack-trial.md](migration-agent-pack-trial.md)) across `agni-packages` (`rhift`, `veyl`, `weft`, `syn`) at `0e2a4e71c` recorded baseline gaps prior to post-audit package migration | proof of migration | D7.8 | — | Baseline trial (`migration-agent-pack-trial.md`) complete; `agni-packages` → `veyl` → `rhift` → `vortex-crux` migration runs next | L11.1, L11.2, L11.3 | med | — |

## 11. Long term

| Id | What | Condition |
|---|---|---|
| L-SH | Self-hosting: one deliberate port of the C++ frontend to Agni from tag `frontend-cx-final` | after the language is frozen (spec stable, L phase done) |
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

Status at `5c165ac13`: **105 of 109** roadmap rows complete (`L11.1` ongoing awaiting post-audit `L11.4` guide/fix-it repairs, `L11.3` awaiting `L11.1` closure, `L4.8` deferred to quiet-host Hardening Phase `HD-004`/`HD-010`, `L11.4` read-only baseline trial recorded at `1a0106b8f` prior to consumer migration).
Keep the feature inventory (L2.3) and executable manual examples (L6.2) current as the language changes.
The dependency column controls ordering within each phase. Where the ledger requests evidence, collect it before expanding the approved scope.
