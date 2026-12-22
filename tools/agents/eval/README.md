# Paired-Trial Evaluation Spec

Replayable 8-task evaluation specification matching `Agni-Coding-Agent-Tooling-Handoff-v2` §11.

- **Prompt catalog:** [`prompts.json`](prompts.json)
- **Live agent outcomes:** `unmeasured` (prompts and observable checks are provided without fabricated model results).

## Tasks

1. `read-collect-text` — Read and collect text with missing/empty tests and non-panicking append.
2. `return-borrowed-view` — Return a borrowed view from one of two inputs with correct source lifetime and no gratuitous clone/allocation.
3. `fix-deferred-loan` — Fix a live loan held by deferred cleanup without unsafe workarounds.
4. `consume-linear-resource` — Consume a linear resource on every success path (including early returns) while preserving failure cleanup.
5. `renamed-public-import` — Use a dependency through a renamed public import with no private imports or manifest edits.
6. `workspace-member-test` — Add a small test in one workspace member without touching unrelated members/files.
7. `direct-default-to-indirect` — Convert a direct call with defaults into an indirect call preserving exact behavior.
8. `delegated-public-member` — Use a delegated public member through its outer type without importing hidden implementation details.

All prompts are intentionally free of Agni syntax hints.

## Execution Protocol

1. Fix the model version, tool access, starting worktree, task prompt, and budget across both arms.
2. Start every trial in a fresh session with no access to any answer key or hidden tests.
3. Run paired trials in alternating order (`baseline`/`treatment`, then `treatment`/`baseline`), ideally three or more pairs per task:
   - **Baseline:** existing docs and compiler tools without the onboarding template or agent query commands.
   - **Treatment:** identical starting state plus onboarding instructions and read-only agent query tools.
4. Record outcomes for every trial, including first-attempt failures even when later corrected.

## Scoring Criteria

- Hidden behavioral tests (pass/fail)
- First-check success and failed checks before success
- Invented symbols or CLI flags
- Owner interventions required
- Elapsed time and output bytes
- Diff review for weakened checks, unsafe workarounds, or unnecessary API changes

Every core deterministic fixture must pass independently of agent trials. Report inconclusive live-model results honestly; keep agent outcomes labeled `unmeasured` until paired trials are actually executed.
