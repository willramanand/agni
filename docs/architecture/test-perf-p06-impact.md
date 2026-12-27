# Test-Perf P06 — Conservative Test Impact Analysis

> Status — implemented. Reviewed at `5c17f9e39`.

## Purpose

Accelerate narrow local edit feedback while guaranteeing zero silent omission of
required failures through conservative reverse dependency walks, ownership
rules, prerequisite closure, and broad full-scope fallbacks.

## Components

- `scripts/test_perf/impact.py`:
  - `ImpactGraph`: directed provider-to-consumer graph with transitive BFS
    reverse closure and prerequisite expansion across both old and new graph
    generations (handling deletions and renames).
  - `CONSERVATIVE_OWNERSHIP_RULES` and `GLOBAL_CHANGE_PREFIXES`: enforces broad
    fallback on shared compiler model, target, base, platform, CMake, or
    planner edits, incomplete graphs, or invalid baselines.
  - `select_impacted`: unions reverse closure, ownership rules, new tests,
    unresolved previous failures, and mandatory smoke tests; prioritizes
    unresolved failures first; transparently discloses `partial_due_to_filter`
    when an explicit user filter excludes impacted tests.
  - `evaluate_shadow_recall`: measures recall across full vs selected failures
    while reporting `unmeasured` when zero failures occurred.

## Verification and Rollback

Verified by `tests/test_tp06_impact.py`. Rollback: disable impact selection and
run the full scope while retaining duration ordering.
