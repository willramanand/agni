# L6.7 specification adoption draft

> Status — implemented. Reviewed at `9d045aef7`.

This document prepared **L6.7** ([LD-007](language-decision-ledger.md#proposed-details-and-remaining-recommendations))
and is now **adopted** (user-approved 2026-12-12) in [the language specification](../Crux_Language_Spec.md)
(Section 1 *Complexity and Inference Principle*, Section 1 *Feature-evaluation criteria (F1–F8)*, and
Section 17 *Inference-Publication Rule*). The quiet-host F4 1% edit-budget rerun below remains
tracked as hardening debt.

## Readiness and F4 status

The [inference principle evaluation](inference-principle-evaluation.md) (`da9038380` / `917ea7839`)
applied the proposed Complexity and Inference Principle, N1–N15, F1–F8, and the
Inference-Publication Rule to:

- **Accepted direction:** implicit legal moves at return ([LD-031](language-decision-ledger.md#additional-user-decisions-on-2026-12-12), [return-moves.md](return-moves.md)).
- **Rejected alternative:** general last-use moves throughout a body ([LD-020](language-decision-ledger.md#alternatives-the-review-recommends-rejecting)).

The evaluation closed F1–F3 and F5–F8 and confirmed that the borrow-heavy F4
workload stayed within its 5% budget (paired wall `-0.72%`, spread `-2.47%` to
`+0.84%`, equal borrow work). The Vortex edit trial could **not** resolve the
1% edit-time budget because host contention (`32%` CPU above the `25%` cap and
outside compiler processes on nine readings) produced spreads wider than 1%
(`one-body` `+0.19%`, spread `-1.68%` to `+1.24%`; `new-instance` `-0.03%`,
spread `-1.08%` to `+1.70%`).

### Required quiet-host F4 rerun (DEBT)

Before applying this draft to `docs/Crux_Language_Spec.md`, rerun the matched
`one-body` and `new-instance` pairs from
[the F4 reproduction recipe](inference-principle-evaluation.md#reproduction)
on an idle host (no parallel builds, `--wait-idle 12 --max-wait 90 --quiet-cpu 25`,
with enough pairs to bound spread within the 1% edit budget) between baseline
`99daae13f` and candidate `343007053`.

---

## Proposed spec text 1 — Complexity and Inference Principle

**Target placement:** `docs/Crux_Language_Spec.md`, Section 1 (*Governing rules*),
replacing/extending rule 5 (`Ordinary code SHOULD require mostly local compiler analysis...`)
and harmonizing with rule 11 (*Feature filter*) and Section 5 (*Copy and move*).

```markdown
### Complexity and Inference Principle

A Clynx program states ownership, external contracts, and actions with observable
runtime costs—including heap allocation, synchronization, suspension, and
failure—explicitly at declarations and call sites. The compiler MAY infer facts
that follow predictably and safely from local code or declared contracts,
provided inference introduces no hidden runtime work and weakens no safety
diagnostics. An inferred fact read by any consumer outside the defining body
MUST be published in the defining item's interface fingerprint (or package-internal
summary for package-scoped facts); inference MUST NOT inspect another unit's body.

Language rules prefer a general structural mechanism, capability rule, or library
operation over a new special case, and assign each concept one canonical
spelling. Sealed annotations under reserved compiler namespaces carry compiler
contracts; user-defined annotations carry explicit policy and metadata hints.

*Note on ownership visibility:* Return position supplies the visible transfer
context for implicit legal return moves (Section 5). For a legal transfer in
return position, `return value;` is the canonical spelling and `return move value;`
remains valid; ordinary calls and assignments continue to require explicit
`move`.
```

---

## Proposed spec text 2 — Feature-Evaluation Criteria (F1–F8)

**Target placement:** `docs/Crux_Language_Spec.md`, Section 1 (*Governing rules*,
immediately following the *Feature filter* / *Complexity and Inference Principle*)
or Section 21 (*Conformance and validation gates*) as normative design-review
guidance for language and compiler proposals.

```markdown
### Feature-evaluation criteria (F1–F8)

Every language or compiler simplification proposal MUST compare four alternatives—keeping
the current rule, composing existing rules, a library solution, and the proposed
compiler change—and record impacts on allocation, copying, reference counting,
synchronization, dispatch, runtime dependencies, generic instantiation, incremental
invalidation, diagnostics, freestanding execution, and teachability. Each proposal
MUST be evaluated against all eight criteria below; measured timing and work
budgets are set in the active engineering roadmap.

| Criterion | Requirement | Acceptance measure |
| --- | --- | --- |
| **F1 Non-negotiables** | Passes all non-negotiable language invariants: no GC, no automatic refcounting, no implicit heap allocation, no hidden ownership transfer, no hidden synchronization, no mandatory async runtime, no textual preprocessor, no unrestricted implicit conversions, no class inheritance, no exceptions, no weakened safety, no checks dropped in optimized builds, no whole-program analysis for ordinary code, C ABI and freestanding preservation, and no unmeasured build-time cost. | Checklist verified against Section 1 and Section 21. |
| **F2 Simplification** | Justifies its concept and token count through measured source simplification or a required soundness repair. | Site and token counts measured across `std`, packages, and representative workloads (excluding generated outputs). |
| **F3 Local reasoning** | A reader can predict program behavior from the local body and the declared signatures it calls. | No body-to-caller inference edges across package boundaries. |
| **F4 Build cost** | Incremental edit and borrow-checking costs are measured by paired A/B benchmarking. | Matched A/B runs on the benchmark harness within the roadmap budget (default: ≤ 1% synthetic edit time; ≤ 5% borrow-heavy checking time). |
| **F5 Diagnostics** | Diagnostics exist before the feature ships: every new rejection has a registered error code, rule name, and—when mechanical—a reviewed fix-it. | Diagnostic registry entry and parity fixtures present prior to first emission. |
| **F6 Migration** | Breaking changes have a documented migration path and mechanical tool support where automatable. | Migration guide entry (ID, revision, reason, examples, search, rewrite, diagnostic, verification) plus mechanical fix-it when unambiguous. |
| **F7 Single implementation** | Exactly one compiler implementation exists; shared tables are generated rather than hand-ported. | Single C++ frontend/checker path and generated registries verified. |
| **F8 Evidence of demand** | Demand is backed by real consumer counts, failing scenario fixtures, or a soundness requirement. | Measured consumer corpus counts, scenario regressions, or soundness proof attached. |
```

---

## Proposed spec text 3 — Inference-Publication Rule

**Target placement:** `docs/Crux_Language_Spec.md`, Section 17 (*Compiler architecture
and build performance*), immediately after the module interface and cache-key
paragraphs.

```markdown
### Inference-Publication Rule

Inference MUST NOT create cross-unit body dependencies. Any inferred fact read
outside its defining body MUST be bound to a declared contract or published in an
explicit, versioned boundary artifact that participates in incremental cache keys:

| Inferred fact | Permitted reader scope | Publication channel |
| --- | --- | --- |
| Instance borrowedness (`ref`) | Any caller | Field types and generic arguments in the published module interface fingerprint (no new cross-unit edge). |
| Generic parameter borrow admission (`Owned` / defaults) | Any caller | Declared generic parameter bounds in the published signature. |
| Returned borrow origin defaults (`from`) | Any caller | Declared parameter and return signature only. |
| Inferred receiver field views | Same package only | Package-internal summary section excluded from the external package interface fingerprint; cross-package callers use written views. |
| Closure parameter/return/capture inference | Enclosing body only | Body-local; escaping callable values use explicit `Fn`/`FnMut`/`FnOnce` bounds or a nameable environment. |
| Async operation frame layout | Any caller holding the operation by value | Published layout record in the module interface. |
| Async operation `Transfer` / `Share` guarantees | Any caller | Determined by the declared signature and `@task::local` / `@task::no_share` policy; checked against frame slots locally. |
| Structural capabilities (`Copy`, `Plain`, `Zeroable`, markers) | Any caller | Computed once per canonical type/formula and published in the interface fingerprint and verified standard-library snapshot. |

Private body edits that leave published interface facts and inlined bodies
unchanged MUST NOT invalidate downstream units outside the permitted scope. Cache
diagnostics (`--explain-cache`) MUST name the changed published fact when an
interface fingerprint invalidates an importer.
```
