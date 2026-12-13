# Clynx Package Migration Agent Brief (L11.3)

Self-contained runbook for migrating Clynx packages across breaking compiler and standard-library updates using the canonical `clynx` / `clynxc` toolchain and `clynx fix --migrate`.

References:
- [Language migration guide](language.md) — manual migration rules, examples, search patterns, and verification steps.
- [Migration fix-it engine](../architecture/migrate-fixit-engine.md) — `clynx fix --migrate` contract and safety guarantees.
- [Clynx naming sweep](../architecture/clynx-naming-sweep.md) — canonical Clynx binaries, manifests, env vars, and legacy Crux aliases.

---

## Step 1 — Pin compiler revision and verify toolchain coherence

1. Record the compiler repository commit (`git rev-parse --short=9 HEAD`) and build or select the matching toolchain binaries (`clynx` and `clynxc`). Never run a stale `clynxc` binary against an updated `stdlib/std` checkout; rebuild both binaries before testing any package.
2. Verify canonical tool identity and versions:
   ```sh
   clynx --version
   clynxc --version
   clynx capabilities --format json
   ```
   Confirm `clynx` and `clynxc` report the same `compiler_version` and `"component": "clynx"`.
3. On Windows hosts executing native builds or tests, verify the MSVC/Windows SDK `INCLUDE`, `LIB`, and LLVM `PATH` (`lld-link`, `rc.exe`) environment is active.
4. If the target package still uses legacy Crux project metadata (`crux.toml`, `crux.lock`, `.crux/`, `crux-fmt.toml`), migrate the package layout first:
   ```sh
   clynx migrate --dry-run --manifest-path path/to/crux.toml
   clynx migrate --manifest-path path/to/crux.toml
   ```

## Step 2 — Run `clynx fix --migrate <id|all>` (preview, apply, verify)

1. Always start with a dry-run preview (dry-run unified diff is the default and writes zero files):
   ```sh
   clynx fix --migrate all --manifest-path clynx.toml --offline
   ```
   Pass `--format json` to inspect machine-readable fields (`migrate_id`, `dry_run`, `applied_files`, `applied_fixes`, `diff`, `deferred`) and raw compiler diagnostics (`compiler_report_json`, schema 1.2). To run a single migration ID (for example `L7.12`, `LC3`, `LC6`, `L-DX.2`, `L-OWN.5`, `L-OWN.6`, `L-OWN.7`), pass `--migrate <ID>`.
2. Review the unified diff (`--- a/...`, `+++ b/...`) for unintended edits. Apply validated edits only with `--apply`:
   ```sh
   clynx fix --migrate all --apply --manifest-path clynx.toml --offline
   ```
3. Verify idempotence (empty second diff):
   - In `--format json`, confirm `"verified_empty_second_diff": true`.
   - Re-run `clynx fix --migrate all --manifest-path clynx.toml --offline` and confirm empty diff output (`applied_fixes: 0`, `applied_files: 0`).
4. Respect all-or-nothing rejection errors (never bypass with manual partial patches from stale JSON):
   - `PKG0001`: unknown migration ID or invalid flag combination (`--dry-run` + `--apply`).
   - `PKG0002`: target path escapes package containment or crosses a symbolic link / junction.
   - `PKG0011`: stale `original_sha256`, out-of-range edit span, overlapping edits, mixed workspace/external multi-edit fix, missing `applicability`, or non-empty second diff after apply. Re-run `clynx fix --migrate` against current sources.

## Step 3 — Resolve remaining manual and judgment-call items

1. Inspect every entry under `deferred` (or printed on stderr under `Deferred manual review items`):
   ```text
   src/file.cx:line:col [CODE/rule] -> see docs/migration/language.md#<anchor>
   ```
2. Open the cited section in [language.md](language.md) and apply the documented semantic fix:
   - Ownership & borrows (`L-DX.2`, `L3.3`, `L-OWN.*`): verify explicit `move` semantics, `from` source contracts, and destructor lifetimes instead of cloning blindly.
   - Async & capabilities (`L10.0`, `L10.0b`, `LC1`, `LC2`, `LC3`, `LC6`): verify `Transfer` / `Share` invariants, `@task::local`, linear cancellation/rollback paths, and explicit `impl Copy` / `impl Plain` / `impl not X;` declarations.
   - Code patterns (`L3.4`, `L3.7`, `L0.4`, `L1.3`, `L2.3`): update bounds, match/result arms, capability readers, and build scripts per each section's search pattern and rewrite rules.
3. Also scan package diagnostics for non-blocking warnings (for example `W0925` narrowing casts or lints without `fixes[]`) and update test expectations or reject fixtures if error codes shifted (`L1.3`).

## Step 4 — Build, test, record gaps, and rerun

1. Run full target checking and native build/tests:
   ```sh
   clynx check --manifest-path clynx.toml --offline
   clynx build --manifest-path clynx.toml --offline
   clynx test --manifest-path clynx.toml --offline
   ```
2. Run any repository-specific verification scripts (e.g., cross-target matrix checks and `// expect-error: E####` negative fixtures such as `tools/check.py --clynx <path>`).
3. Record any remaining gaps (stale toolchain rebuild issues, missing mechanical `fixes[]` emitters, cross-platform checks, non-blocking warnings), resolve any actionable code/test issues, and rerun the full build and test gate before committing.
