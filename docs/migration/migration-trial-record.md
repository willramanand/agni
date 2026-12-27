# L11.3 Agent Pack Trial Record (`packages/syn`)

Dry-run trial of [the migration agent brief](AGENT-BRIEF.md) executed against a **disposable copy** of `packages/syn` in `%TEMP%` (`$env:TEMP\l11-3-syn-trial`). The source checkout in `agni-packages/packages/syn` was not modified.

## 1. Environment and Pinned Revision

- **Compiler worktree revision:** `4b1ee2b99`
- **Tool binaries:** `build-release/agni.exe` (`agni 0.4.1-prototype`) and `build-release/agnic.exe` (`agnic 0.4.1-prototype`)
- **Host / environment:** Windows (`windows-x64`), MSVC + Windows SDK `INCLUDE`/`LIB` and LLVM tools on `PATH`
- **Package fixture:** disposable copy of `packages/syn` (`agni.toml`, `agni.lock`, `src/`, `tests/`, `tests/reject/`, `tools/check.py`)

## 2. Step-by-Step Execution Log

1. **Initial coherence check caught stale compiler binary:**
   Before rebuilding `agnic.exe` onto `4b1ee2b99`, invoking a pre-L-OWN.3 `agnic.exe` against the updated `stdlib/std` tree failed with 4 `E0902` (`reference liveness could not be established`) diagnostics in `stdlib/std/collection/deque.agni` and `hash_map.agni`, which masked `syn` compile diagnostics and caused `secret_implicit_copy.agni` to report `['E0205', 'E0902']` instead of `['E0205']`. Rebuilding `agnic`, `agni`, `crux-bins`, and `fmt-cx-tool` (`BUILD: OK`) immediately eliminated the false failures, confirming Step 1 of [AGENT-BRIEF.md](AGENT-BRIEF.md).
2. **`agni fix --migrate all` (dry-run preview):**
   - Exited `0` (`status: "success"`, `migrate_id: "all"`, `dry_run: true`, `applied_files: 0`, `applied_fixes: 0`, `diff: ""`, `deferred: []`).
   - JSON 1.2 compiler report passed with `checks: {ownership: "passed", syntax: "passed", types: "passed"}` and one non-blocking lint warning: `W0925` (`narrowing cast usize as u32`) at `src/backend/win32/credman.agni:297:20` (`fixes: []`).
3. **`agni fix --migrate all --apply` (apply + post-apply check):**
   - Exited `0` with `dry_run: false`, `applied_files: 0`, `applied_fixes: 0`, `verified_empty_second_diff: true`.
4. **Package check, build, and `tools/check.py` rerun:**
   - `agni check --manifest-path agni.toml --offline`: PASS (exit `0`).
   - `agni build --manifest-path agni.toml --offline`: PASS (exit `0`).
   - `python tools/check.py --agni build-release/agni.exe`: `[syn] PASS`
     - Cross-target checks (`check` and `check --test` across `windows-x64`, `windows-arm64`, `linux-x64`, `linux-arm64`, `macos-x64`, `macos-arm64`): `12/12` OK.
     - Reject fixtures (`tests/reject/*.agni`): `6/6` OK (`secret_copy_bound.agni -> E0102`, `secret_from_list_private.agni -> E0111`, `secret_implicit_copy.agni -> E0205`, `secret_no_clone.agni -> E0100`, `secret_no_eq.agni -> E0102`, `secret_private_field.agni -> E0111`) + control program compiled cleanly.
     - Unit tests (`syn-tests.exe`): `27 passed; 0 failed; 0 skipped; 0 filtered out`.
     - Program tests (`directory.agni`, `memory_store.agni`, `names.agni`, `native_store.agni`, `readme_example.agni`, `secret.agni`): `6 passed; 0 failed`.

## 3. Observed Gaps

1. **Compiler/stdlib tree coherence prerequisite:** When checking out or fast-forwarding the compiler repo, running a stale `agnic` against a newer `stdlib/std` produces misleading stdlib `E0902` errors and breaks reject-fixture code assertions. Step 1 explicitly requires rebuilding/verifying matching `agni` + `agnic` before migrating.
2. **Pre-migrated trial target:** `packages/syn` had already been migrated (`agni.toml`, `agni.lock`, 0 breaking errors under `4b1ee2b99`), so mechanical rewrite and manual resolution paths were verified directly by [the migration fix-it test suite](../../tests/integration/test_oo_and_migration.py) (`6/6` pass) while end-to-end unmigrated `agni-packages` rewrites (`weft`, `rhift`, `veyl`) wait on L11.4 and upcoming L7.12/LC3/LC6 compiler emitters.
3. **Windows host SDK environment:** Bare shells without `INCLUDE`, `LIB`, and LLVM `PATH` fail native link steps inside `tools/check.py`; documented in Step 1 of [AGENT-BRIEF.md](AGENT-BRIEF.md).
4. **Non-blocking lint (`W0925`):** `src/backend/win32/credman.agni:297` emits `W0925` (`narrowing cast usize as u32`) with `fixes: []`; does not affect build or CI pass.
