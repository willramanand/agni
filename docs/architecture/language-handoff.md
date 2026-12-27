# Language implementation handoff

> Status — accepted. Reviewed at `cc33476b4`.
> This guide indexes the plan. Approval comes from the dated decisions.

## Current checkpoint

**13 December 2026. Final Phase 2/7 integration and Fable Wave 1–Round 3 audit fixes at `dd759619a`.**
The roadmap tracks 105 of 109 rows complete across Phases 0–7 (Phase 0 `22/22`, Phase 1 `12/14`, Phase 2 `10/10`, Phase 3 `12/13`, Phase 4 `12/12`, Phase 5 `15/15`, Phase 6 `13/13`, Phase 7 `9/10`). External consumer checkout `agni-packages` is pinned at `33ce86a9`, where master [ecosystem roadmap](https://github.com/willramanand/agni-packages/blob/master/ROADMAP.md) synced all 105 completed Phase 0–7 rows cleanly.

- **Remaining 4 open/partial/deferred rows at `dd759619a`:**
  - **L11.1 ongoing & L11.3 partial:** `1b3d87820`/`bb41145ae` synced [Agni_Language_Spec.md](../Agni_Language_Spec.md), manuals, and [language.md](../migration/language.md) through `LC3`, `LC6`, `L7.12`, `L7.10`, `L5.6`, `L7.1`, `L7.5`, `L10.3`, `L10.9`, `L4.10`, `L10.10`, `L-OWN.5`–`L-OWN.7`, `L-DX.7`, and `L7.2`; `L11.1` stays ongoing and `L11.3` ([AGENT-BRIEF.md](../migration/AGENT-BRIEF.md), `packages/syn` pilot at `6b87717eb`) awaits `L11.4` consumer sweep repairs for final closure.
  - **L4.8 deferred (`HD-004`/`HD-010`):** Quiet-host Windows baseline (`1,570`-object link + `O2` edit timing) is deferred to the uncontended Hardening Phase (alongside quiet-host timing reruns for `L4.2b`, `L4.7` C1/C3, `L6.7` F4 1% edit budget, `L7.3` `<= 1%` Vortex edit timing and optional closure-annotation drop sweep, and `L10.2` ASan stale-wake run). True `L-OWN.6` Vortex `borrow_work` A/B (`a7c242274` vs `b18bae8d2`, `recheck_off`) passed at `+0.0000%` (`21,036,625`, `90,617` runs), while `dd759619a` F30 measures default-on `L4.3` instance recheck cold Vortex at `+20.24%` `borrow_work` (`24,116,719` → `28,998,544`), kept default-on for soundness with `310/310` warm `.iver` reuse + `.pmem` hits. No quiet-host numbers are fabricated here.
  - **L11.4 in progress:** Read-only diagnostic baseline (`1a0106b8f`, [migration-agent-pack-trial.md](migration-agent-pack-trial.md)) across `agni-packages` (`rhift`, `veyl`, `weft`, `syn`) at `0e2a4e71c` recorded compiler/migration gaps prior to post-audit package migration (`agni-packages` → `veyl` → `rhift` → `vortex-crux`).
- **Completed phase highlights (verified on `main` through `dd759619a`):**
  - **Phase 1 (`12/14`):** `L6.7` (`5cdeafae0`), `L11.2` (`a894cb266`/`4b1ee2b99`), `L3.3` (`0db768956`/`e4bf6a639`), `L6.6` (`e98127ba4`/`e16da0495`), `LC1` (`f6a21d371`/`8275a451a`), `LC3`/`LC6` (`fe9415c29`/`9333f7212`), `LC4a` (`0424dc136`/`8e1c23815`), `L7.12` (`0e2b7b592`).
  - **Phase 2 (`10/10`):** `L-OWN.3`/`L-OWN.4`/`L-DX.1`/`L-DX.8` (`d3f1f40b8`/`ebc7f3fe7`), `L-OWN.5`/`L-OWN.6` (`1a6b39cdd`/`b18bae8d2`/`292b567d3`), `L-OWN.7` (`4d82ff8d9`/`9b7ad931f`), `L-DX.7`/`L7.2` (`3bec52266`/`0e2a4e71c`/`ef2cab1bf`/`5c165ac13`).
  - **Phase 3 (`12/13`):** `L4.2` (`e08ece642`), `L4.2b` (`896ebf0e9`), `L4.3` (`8446c19fb`), `L4.4` & `L-OWN.8` (`f4c476098`/`08abcaff0`), `L4.5` (`abbc8590b`), `L4.6` (`ea789e8f6`), `L4.7` (`aa37d6d98`/`32b3c021e`), `L4.9` (`e33ad52a5`/`11d801304`; `.cxpkgmod` `http3` `OrderedMap` follow-up tracked in Hardening), `L4.10` (`fcb5f90ff`/`650a5316a`), `L1.4` (`438388835`), `L0.4-daemon` (`376f892aa`/`e4bf6a639`).
  - **Phase 4 (`12/12`), Phase 5 (`15/15`), Phase 6 (`13/13`), Phase 7 (`9/10`):** `L7.3` (optional closure-annotation sweep & Vortex `<= 1%` timing deferred to Hardening)–`L7.11`/`L-DX.3`/`L-DX.4`/`L-DX.6`/`LD-035`, `L5.0`–`L5.7`/`L7.1`/`L7.5`/`LD-033`/`LD-034`/`LD-039`/`LC5`, `L10.1`–`L10.11`, `LC4`/`LC7`/`LC8`/`L9.3`/`L9.5`/`L6.4`/`L8.1`–`L8.3` all merged with CTest coverage on `main` (incl. `198e69b62` `F1`–`F25` Wave 1 fixes).

Refresh this checkpoint after each integrated batch and verification
outcome. Distinguish published commits from work under review. Confirm the
branch heads, results and next owner before treating a handoff as complete.

## Start here

1. Open the [ecosystem roadmap](https://github.com/willramanand/agni-packages/blob/master/ROADMAP.md)
   at **L — language + compiler**. Its checkboxes track delivery. Find the first
   incomplete phase and choose a ready row by ID in the [detailed roadmap](language-simplification-roadmap.md).
   Read its objective, dependencies, gate and migration flag. Section 2 explains
   retired IDs. An early delivery such as L-DX.2 counts once in its own phase.
2. Read the [language ledger](language-decision-ledger.md) for that change.
   The latest dated decision controls. The [matrix](language-decision-matrix.md)
   compares alternatives. The [design](language-simplification-design.md) and
   [capability plan](structural-capabilities.md) include proposals. The separate
   [historical index](../ledger.md) explains older source citations.
3. Verify both checkouts with the commands below. Compare local branches and
   remote heads. Preserve local work and check for a reviewed implementation
   that has landed since the last update. Do not infer delivery from a proposal,
   an old passing log or a branch name.
4. Record the current behavior and a failing regression before fixing a bug.
   Start a design note before a multi-file change. Use separate builder worktrees,
   up to three concurrent builders. Keep the primary trees out of builds.
   Require independent review. Add a fresh verifier for review fixes involving
   networking, persistence, security or threading. The lead fast-forwards and
   pushes without attribution trailers. Recheck after integration.

This is the compiler work plan. L11.3 produces a separate, self-contained
brief for agents **migrating consumers**. The [migration guide](../migration/language.md)
starts at the first break and stays current throughout every phase.

### Check the two repositories

From a Cairn worktree, substitute the path to the matching packages checkout.
The last command is offline and works with source archives.

```text
git status --short --branch
git log -1 --oneline
git ls-remote origin refs/heads/main
git -C ../agni-packages status --short --branch
git -C ../agni-packages log -1 --oneline
git -C ../agni-packages ls-remote origin refs/heads/master
python -I scripts/check_language_handoff.py --packages-root ../agni-packages --self-test
```

The checker compares IDs, phases, completion marks and the overall row
count in the checkpoint. It checks gate columns and decision coverage.
A mismatch requires reconciliation
against actual commits and tests. It cannot establish that a test passed or
that an implementation matches its description. The publication checkbox
before Phase 0 and long-term work after Phase 7 are outside the 109 rows.

## Evidence required in every phase

Each phase inherits [the common requirements](language-simplification-roadmap.md#1-rules-for-every-row).
Apply the row gates **and** the phase exit checks below. Keep a prototype
limited to the approved experiment. A measurement or deferral closes with
the required evidence and recorded decision. A missing approval remains
open. Never turn a proposed feature into a shipping requirement by checking
off its prerequisite.

- Review N1–N15 in [design §0](language-simplification-design.md#0-principles).
  Preserve explicit runtime costs, ownership, safety in optimized builds,
  freestanding use and the C ABI. Evaluate proposals against F1–F8 and record
  the failing alternatives. L6.7 governs specification adoption.
- Use [A1–A8](language-simplicity-audit.md) to identify each probe, including
  the investigator number when names repeat. Check the source into tests
  if it only exists in the report. Record both an accepted case and a nearby
  rejection for rule changes. Verify the expected diagnostic at the right
  location. Update the manual, registry, feature inventory and approved spec
  text with the change.
- For breaks, record the revision, diagnostic, old and new examples,
  search, rewrite and test in L11.1. Supply L11.2 edits for mechanical cases.
  Sweep affected std, compiler and package callers in the same phase.
  Keep API and ownership choices under human review.
- For reuse changes compare cold, warm, edited and restored builds on identical
  inputs. Require matching artifacts, behavior, diagnostics and reachable
  instances against clean builds. Check both invalidation and unaffected reuse.
  Measure [work](compiler-work-counts.md) separately from [quiet timing](vortex-edit-baselines.md).
  Match compiler settings, tools, caches and host load. Keep sample spread
  and contention flags. The default inference or checking budget is at most
  1% added synthetic Vortex edit time. F4 also tests borrow-heavy time at 5%.
  LD-017 separately caps **borrow work** growth at 5%. A noisy or inconclusive
  run leaves its timing gate open. Synthetic Vortex is a generated workload.
  Consumer checks require the real project and must preserve its pin.

### Run the gates

Build and run touched tests at each step. Use [the gate runner](../../scripts/gates.ps1)
for build, formatting, static analysis, Fast, performance and sanitizer jobs.
Use full suites nightly and at phase exit on Windows and Linux. For a
configured Release tree with [Linux vendors staged](linux-vendor-stage.md)
where applicable, replace `BUILD` and `COMPILER` below. Use the platform's
native toolchain environment. Inspect the test inventory before filtering.

```text
cmake --build BUILD
ctest --test-dir BUILD -N
ctest --test-dir BUILD -C Fast -L fast --no-tests=error --output-on-failure
ctest --test-dir BUILD -LE "debugger-ext|perf-target" --no-tests=error --output-on-failure
python -I tests/test_diagnostics_a7.py COMPILER --require-complete
```

Require zero unexpected failures. Account for every skip, retry, fallback
and excluded label. Run separately required debugger, sanitizer and quiet
performance tests. [Hosted Linux Fast shards](linux-ci.md) cover two Clang
patches. Check the pushed revision and keep the two full local suite results
separately. Reproduce failures on the parent before attributing them to an
existing issue.

## Phase exits

### Phase 0 — Restore correctness and establish baselines

**Start** with the archived frontend tag and pre-fix probes. **Goal** is one
C++ frontend, reproducible builds and sound checking before relaxing rules.
**Exit** requires the 22 rows and both host baselines. Recheck mixed compiler
and daemon identities, untrusted std lookalikes, scoped generic instances,
async handoff and cancellation. Keep the 49 ergonomics cases, forced instance
checks, diagnostic registry and L4.1 edit counters. The [recorded runs](language-simplification-roadmap.md#3-phase-0--correctness-and-baselines)
distinguish the Linux clock failure, reruns and age-wait correction.

### Phase 1 — Make contracts and migration testable

**Start** from Phase 0. **Goal** is trustworthy diagnostics and published
capabilities before further source changes. **Exit** requires all 14 rows.
Check `features-inventory`, manual examples, `doc-links` and `doc-rationale`.
Require [strict A7](diagnostic-replay.md) on every diagnostic, per-code JSON
and editor controls, no action chosen by English message text and parity
across compiler, project, daemon and cache paths. L3.3 unlocks L11.2, then
trial L11.3 on one package. LC1 must preserve verdicts and linear work.
Complete LC3 and the LC4a owner audit before relaxing generic borrowing.
Verify LC6 promises with private-field edits and migration previews.
Finish branding, surface sweeps and the [L6.7 evaluation](inference-principle-evaluation.md)
with explicit adoption status. L11.1 remains a continuing duty after this exit.

### Phase 2 — Simplify ownership without widening escapes

**Start** with L11 tooling, L4.1 counters and the LC4a audit for borrowed
instances. **Goal** is fewer explicit workarounds while preserving lifetime,
transfer and cleanup rules. **Exit** requires all 10 rows. Run
`ergonomics-scenarios`, both borrow model and differential tiers and the
temporary-owner, field, union-origin and aliasing tests. Require no unsound
acceptance. Explain every disagreement and compare borrow work before and
after. Verify std, packages and Vortex after sweeps. Preserve the
[early return rule](return-moves.md). Keep LD-017 at prototype scope.

### Phase 3 — Reuse work without changing the program

**Start** with L4.1 and L1.1. **Goal** is to halve edit time and borrow
work, then target subsecond edits. **Exit** requires all 13 rows. At every
step compare classic, synthetic Vortex and `incremental-fuzz` cases to clean
builds. For L4.2 require at least 1,400 summarized units and at most 30%
of cold borrow work. Preserve the separate L4.2b partition target. Reject
corrupt replay records. Verify edited package and daemon invalidation,
depfile coverage and byte equality across worker counts under TSan. Report
the 400 ms optimized Windows edit target separately from correctness.

### Phase 4 — Predict calls and prove cleanup

**Start** with L3.7 for typing, L3.3 for diagnostics, L-OWN.8 for teaching
and LC4a for erased owners. **Goal** is locally predictable closure behavior
and exactly one cleanup duty per live owner. **Exit** requires all 12 rows
and the [design §8 matrix](language-simplification-design.md#8-unified-cleanup-behavior-matrix).
Cover all eight rules. Trace ownership and scope destruction in reverse
registration order, transfer the duty on move, clean ordinary errors, enforce
linear consumption, honor panic termination and test cancellation. Exercise
every value and exit cell using traces, compile failures or subprocess
termination as specified. Check partial construction, partial moves,
uncalled captures, joined threads and no implicit retry after a short
write. Label later async cases with their Phase 6 dependency and rerun
the matrix there. Preserve the distinction between closure typing and
proposed capture inference.

### Phase 5 — Pay only for used library code

**Start** with L4.6 for SQL imports, LC1 and LC2 for sealed contracts,
and L7.3 for Result adapters. **Goal** is cheap imports and one shared
definition per primitive. **Exit** requires all 15 rows. Measure UUID
executable size, dependencies, loaded bodies and imports with the L5
thresholds. Compare pure re-exports to actual vendor calls. Verify contract
cards, migrated names, stream round trips and typed causes. Keep traces
cost-free when disabled. Preserve HTTP and the SQL core in std. Verify
driver targets and record QUIC/H3 costs before choosing placement. Keep
the evidence for both deferred error-language decisions.

### Phase 6 — Make async scheduling and cancellation predictable

**Start** with L10.0, L10.0b and L10.11a. Follow the revised
[recommended async order](language-simplification-roadmap.md#9-phase-6--async-and-concurrency).
The dependency column, phase gates, ledger and async safety requirements
are mandatory even if independent work runs earlier.
**Goal** is safe suspension, progress and bounded cleanup. **Exit** requires
all 13 rows. Run the parking, pinning, frame lifetime, child cancellation,
repoll, wake and guard cases under the specified ASan and TSan jobs.
Trace before first poll, at each suspension, after completion and at grace
expiry. Synchronous fallback must release once even if asynchronous cleanup
cannot finish. Check freestanding linkage and executor budgets. Preserve
the repeated borrowed select restriction and generator experiment.

### Phase 7 — Verify the release and migration path

**Start** with LC4a and LC5 contracts, then LC4 before LC8. **Goal** is
auditable boundaries and reproducible upgrades. **Exit** requires all 10
rows. Recount and classify every current unsafe site against the 173 opt-ins
and 1,798 blocks in the audit. Explain changes and leave no unreviewed site
or category D name check. Run backend, panic, formatter and tooling matrices
and the 20-run stability check. Complete L11.4 in order on agni-packages,
veyl, rhift and vortex-crux. Record the revision, fixes, build and tests
for each. Repair the guide and tooling before the next trial. ProjectThoth
requires a separate request.

## Decision map

Use the ledger for the exact language and date. A recommendation remains
a proposal, including a recommendation to reject an alternative. For mixed
decisions the approved part is stated explicitly.

| Decision | Rows or scope | Boundary to preserve |
|---|---|---|
| LD-001 | L0.4, L0.4a | One supported C++ frontend. Preserve the tag and regression coverage. |
| LD-002 | All | Breaking changes need a reason and migration plan. |
| LD-003 | L11.1, L11.2, L11.3, L11.4 | Publish the guide and agent pack. Test mechanical rewrites on consumers. |
| LD-004 | Long term | Revisit L-SH only after L and a stable specification. |
| LD-005 | L5.7 | Keep one async HTTP server in std. |
| LD-006 | All | The design review alone changed no specification. |
| LD-007 | L6.7 | Approved by user (2026-12-12); adopted in L6.7. Quiet-host F4 1% edit-budget rerun tracked as hardening debt. |
| LD-008 | L10.0 | Approved safety fix. Test pre-poll parameters and suspended slots separately. |
| LD-009 | L-OWN.1, LC2 | Approved safety fix. Verify scope and sealed identity across reuse. |
| LD-010 | L10.0b, L10.7, L10.8 | Approved rollback requirement. Test every cancellation state. |
| LD-011 | L4.2 | Compare replay to clean checking before widening reuse. |
| LD-012 | LC3, LC6 | Syntax proposed. LD-041 governs public promises. |
| LD-013 | LC1a, LC1 | Proposed consolidation. Preserve recursive verdicts and measure work. |
| LD-014 | LC4, LC8 | Proposed conditional Transfer only after affinity audit. Keep Share restricted. |
| LD-015 | L10.3 | Proposed poll context rename. Preserve the distinct cancellation context. |
| LD-016 | L7.5 | Proposed typed adapters. Test causes and exact wrapping. |
| LD-017 | LC4a, L-OWN.5, L-OWN.6 | Prototype only. No new default or removal of opt-ins. |
| LD-018 | L-OWN.8 | Infer within the package. Require external precision in writing. |
| LD-019 | L7.3, L7.8, L7.7, L10.4 | Contextual typing approved on 2026-12-12 (L7.3); capture, cleanup (L7.7), and stable-place (L10.4) gates remain separate. |
| LD-020 | L-DX.2 | Recommend against general last-use moves. |
| LD-021 | L10.6b, L10.6c | Recommend against global spawn. |
| LD-022 | L10.10 | Recommend against mandatory heap frames. |
| LD-023 | L10.4 | Recommend against a universal pin wrapper. |
| LD-024 | L7.3 | Recommend against a second literal grammar. |
| LD-025 | L-DX.1 | Recommend against unrestricted conversions. Preserve narrow shared reborrows. |
| LD-026 | L1.1 | Recommend against putting all std bytes in compiler identity. |
| LD-027 | L4.2 | Recommend against a wholesale query engine rewrite before measurement. |
| LD-028 | L10.0, LC6 | Recommend against public promises inferred from private bodies. |
| LD-029 | L3.3, L-OWN.7 | Recommend against general lifetime parameters. Retain origin contracts. |
| LD-030 | L2.3, L10.10 | Generators stay experimental pending shared stream lowering. |
| LD-031 | L-DX.2 | Revised decision. Implicit legal moves at return include owned fields of by-value receivers. Explicit moves remain legal. Ordinary calls keep their rules. |
| LD-032 | L7.3 | Use immediate context or typed parameters. Infer expression results without consulting later calls. |
| LD-033 | LD-033 | Debug return traces are opt-in with zero cost when off. |
| LD-034 | LD-034, L7.5 | Defer let-else. Measure remaining matches after adapters. |
| LD-035 | LD-035 | Linear writer. Recover the unwritten tail or abort explicitly. Never retry implicitly. |
| LD-036 | L10.6a | No repeated borrowed select without proofs of stability and progress. |
| LD-037 | L10.10 | Prototype lending calls. Reject overlapping mutable operations. |
| LD-038 | L5.1b, L5.7 | Keep HTTP and SQL core. Move drivers, SMTP and policy helpers. Measure QUIC/H3 first. |
| LD-039 | LD-039 | Defer borrowed errors pending provenance and escape proofs. |
| LD-040 | L5.4 | Distinguish allocation from a constructor call. |
| LD-041 | LC6 | Opt-in public Copy and Plain with checked conditional promises. Infer privately. No unsafe override. |

## Reconciled rows and remaining boundaries

The original 102 detailed rows covered 109 master checkboxes unevenly.
Phase 0 now distinguishes the two host and frontend follow-ups (L0.1a,
L0.4a) and the former L10.0b follow-up group (L10.0b-list, DF.4b,
L10.0b-result). Phase 3 includes L0.4-daemon. Phase 4 uses LD-035 for
design D4.6. Phase 6 separates L10.6a, L10.6b and L10.6c. L10.10 keeps
the proposed async forms separate from the approved lending experiment.
These are accounting changes. They grant no new approvals.

After L11.4 and the language gates, inventory **all Agni packages**,
including packages added during L. Apply the final guide against the
released compiler revision, record each package revision and test outcome
and identify any remaining migration work. A pilot or an earlier sweep
does not establish full coverage. Only then resume the framework and
library sequence in the ecosystem roadmap under **Order**. Preserve paused
work, including G2.7, weft and syn. Reconcile work already done in L5.7
before repeating a split. The later std migration still applies to new
library changes. Keep self-hosting, async destructors and the low-priority
panic split outside this sequence until their own conditions are met.

## Completion record

Save this with the change, link it from both roadmaps and update the
ledger for any new decision. Mark the detailed objective `Done.` and
the matching checkbox only when the gate is verified.

```text
Phase and row ID, decision and scope
Base and integrated revisions for compiler and affected consumers
Original failure or baseline, expected result, observed result
Host, tool versions, build flags, exact commands and evidence links
Passed, failed, skipped, excluded, retries and reasons
Change in work and timing, budget and verdict where relevant
Guide IDs, consumer sweep, independent review and verifier where required
Unresolved issue, next test or dependency, and next ready row
```
