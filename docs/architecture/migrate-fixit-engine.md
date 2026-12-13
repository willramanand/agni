# Migration fix-it engine (L11.2)

> Status — proposed. Reviewed at `3005c8371`.

Design note for **L11.2** ([roadmap](language-simplification-roadmap.md#4-phase-1--foundational-simplification),
[design D7.8](language-simplification-design.md#d7-diagnostics-docs-tooling),
[LD-003](language-decision-ledger.md#user-decisions-on-2026-12-11)).
Depends on **L3.3** (`fixes[]` in JSON 1.2) and feeds **L11.3** (the planned agent pack)
and **L11.4** (consumer package migrations).

## Problem

`clynx fix` (`src/project_main.cpp:1525-1748`) already consumes
`machine_applicable` entries from `fixes[]` emitted by `cruxc check --lint --format json`,
but it cannot serve as the language migration engine required by L11.2 for five
reasons:

1. **Error bailout (`PKG0010`).** `run_fix_command` aborts whenever
   `status != "success"` (`src/project_main.cpp:1571, 1594`). Breaking language
   migrations emit compiler **errors** (e.g., `E0003` for `pub(std)` / `inline` /
   `noinline`, `E0863` / `E0102` for capability promises, `E0204` / `E0205`), so
   migration mode must collect mechanical `fixes[]` even when compilation fails.
2. **Write-by-default.** `clynx fix` writes files unless `--dry-run` is passed,
   whereas L11.2 requires **dry-run unified diff as the default** for
   `clynx fix --migrate <id>` and `--migrate all`.
3. **Silent skip of stale/overlapping edits.** `run_fix_command` silently drops
   edits whose `original_sha256` mismatches or whose byte range overlaps
   (`src/project_main.cpp:1663-1668`) and applies remaining files sequentially
   with `crux::replace_file`, risking partial workspace writes.
4. **No migration ID filter or judgment deferral.** JSON 1.2 diagnostics (`docs/diagnostics-1.2.schema.json`)
   encode `code`, `rule`, `title`, and `applicability` (`machine_applicable` vs
   `requires_review`), but carry no mapping to L11.1 migration IDs (`L7.12`,
   `LC3`, `LC6`, `L-OWN.5`, `L-OWN.6`, `L-OWN.7`, `L-DX.2`, etc.), and `clynx fix`
   ignores `requires_review` diagnostics without directing callers to
   [the migration guide](../migration/language.md).
5. **No post-apply recheck.** `run_fix_command` does not re-run `cruxc check`
   after writing to verify idempotence (empty second diff) or surface remaining
   manual items.

*(Note: `clynx migrate` in `src/project.cpp:6145` converts package manifests and
lockfiles from `crux.toml`/`crux.lock` to `clynx.toml`/`clynx.lock`. It stays
separate from `clynx fix --migrate`, which rewrites `.cx` source code.)*

## Approach

### 1. CLI surface (`clynx fix --migrate`)

Extend `clynx fix` in `src/project_main.cpp`:

- `clynx fix --migrate <id>` — run migration fixes matching `<id>` (e.g., `L7.12`,
  `LC3`, `LC6`, `L-OWN.7`, `L-OWN.6`, `L-OWN.5`, `L-DX.2`) across the project
  graph; unknown `<id>` rejects with `PKG0001` listing valid migration IDs.
- `clynx fix --migrate all` — run all enabled mechanical migration rules.
- **Dry-run diff default:** Under `--migrate`, `dry_run` defaults to `true`
  and outputs a unified diff (or JSON edit plan under `--format json`) without
  modifying any file on disk. Pass `--apply` (or `--no-dry-run` if aliased) to
  write validated edits to disk.
- Keep existing `clynx fix [--dry-run]` behavior unchanged when `--migrate` is
  omitted so lint auto-fixing preserves backward compatibility.

### 2. L3.3 `fixes[]` integration & migration metadata

Invoke `cruxc check` with `--format json --diagnostics-version 1.2` (plus an
internal or documented migration mode flag such as `--migration-preview=<id|all>`
for opt-in migrations like `LC6` or `L-DX.2` where old code still compiles or
needs declaration previews):

- **Diagnostic payload (`src/source.cpp:898-925`, `docs/diagnostics-1.2.schema.json`):**
  Keep `applicability: "machine_applicable"` for unambiguous AST/span-verified
  rewrites (e.g., `pub(std)` → `pub(pkg)`, declaration `public` → `pub`,
  `inline`/`noinline` → `@codegen::inline`/`@codegen::noinline`, redundant
  `from`, redundant `impl unsafe`, `<ref T>` → `T` + `Owned`). Keep
  `applicability: "requires_review"` for suggestions that alter ownership or
  API commitments (e.g., `E0102` wrappers, `E0205` moves, `LC6` public `Copy`/`Plain`
  opt-ins).
- **Rule-to-ID registry:** Map each mechanical migration rule name (e.g.,
  `visibility.pub-std`, `visibility.public-keyword`, `codegen.inline-keyword`,
  `borrow.redundant-from`, `capability.redundant-unsafe`, `capability.pub-promise`)
  to its L11.1 guide ID and anchor in `docs/migration/language.md`. Add an
  optional `migration_id` field (or stable rule-prefix table shared between
  `cruxc` and `clynx`) validated in `docs/diagnostics-1.2.schema.json`.
- **Whole-fix atomicity:** Every `fix` in `fixes[]` is an atomic vector of
  `edits[]`. Either **all** edits in a `fix` validate and apply together, or
  the entire `fix` is rejected.

### 3. Validation, conflict rejection & atomic application

Before writing **any** file under `--migrate`:

1. **Path & symlink containment:** Canonicalize every target path against
   `root` and enforce `crux::require_no_links` (`src/project_main.cpp:1639`),
   skipping external dependency checkouts outside the workspace unless
   explicitly targeted by `--package`.
2. **Staleness check:** Read each target file once into memory (`read_bounded`)
   and compute `sha256_hex`. If **any** edit's `original_sha256` disagrees
   with the current file digest or `end_byte > text.size()`, **abort with
   error (`PKG0011` / non-zero exit)** and perform **zero writes**.
3. **Overlap check:** Sort all collected edits per file by
   `(start_byte, end_byte)`. Adjacent zero-width or touching edits
   (`a.end_byte == b.start_byte`) are ordered deterministically only when
   non-ambiguous; any overlapping interval (`a.end_byte > b.start_byte` or
   identical zero-length insertion points from distinct fixes) **aborts
   the entire run with a conflict diagnostic naming both edits/rules and
   performs zero writes**.
4. **Preview vs apply parity:** Generate the updated buffer per file in memory
   first, render the exact unified diff (`--- a/<rel>`, `+++ b/<rel>`) in
   dry-run mode, and under `--apply` write all modified files (via staging /
   `replace_file` only after every file's in-memory transform succeeds).
5. **Post-apply verification:** In `--apply` mode, re-run `cruxc check` on the
   modified project and verify that the targeted mechanical migration fixes
   now produce an empty second diff (`total_fixes == 0` for the applied rule IDs).

### 4. Judgment-call deferral

When diagnostics matching the requested migration ID(s) have
`applicability: "requires_review"` or `fixes: []` (for instance `LC1` recursive
copy redesigns, `L3.7` `Order`/`Eq` semantics, `L3.3` `from` field choice,
`L10.0` `@task::local` vs transferable refactor, `L10.0b` linear rollback),
`clynx fix --migrate`:

- Never guesses or mutates those spans automatically.
- Prints a concise grouped list (`file:line:col [code/rule] -> see docs/migration/language.md#<anchor>`)
  after the diff/apply summary so users and agents resolve judgment calls
  explicitly.

## File map

| Area | Files | Role |
| --- | --- | --- |
| Project CLI & fix engine | `src/project_main.cpp`, `src/project.hpp`, `src/project.cpp` | Parse `--migrate <id\|all>` and `--apply`, default to dry-run unified diff, enforce all-or-nothing SHA-256 and overlap rejection, invoke post-apply recheck, report deferred manual diagnostics |
| Diagnostic schema & emission | `docs/diagnostics-1.2.schema.json`, `src/source.cpp`, `src/crux.hpp`, `src/diagnostic_rules.hpp`, `src/diagnostic_index.inc` | Allow optional `migration_id` / migration-rule metadata, emit complete multi-edit `fixes[]` for mechanical migrations even on error status |
| Compiler migration rules | `src/parser.cpp`, `src/checker.cpp`, `src/borrowing.cpp`, `src/lint.cpp` | Emit `machine_applicable` `fixes[]` for L7.12, LC3, LC6 previews, and L-OWN.* mechanical rewrites |
| Tests & docs | `tests/test_project.py`, `tests/test_diagnostic_parity.py`, `docs/migration/language.md`, planned L11.3 agent brief | Preview/apply parity, zero-write dry run, stale/overlap rejection without partial writes, empty second diff, manual deferral output |

## Verification

1. **Dry-run default & no writes:** Run `clynx fix --migrate <id>` and
   `clynx fix --migrate all` on a fixture with recorded file mtimes and SHA-256
   digests; confirm exit succeeds (or reports planned diff), stdout/stderr
   prints unified diff, and **no** source file is modified.
2. **Preview == applied parity & idempotence:** Apply with `--apply`, confirm
   resulting file contents equal the previewed diff exactly, re-run
   `clynx fix --migrate <id>` (and `cruxc check`), and assert an empty second
   diff and zero remaining mechanical fixes for that ID.
3. **Stale & overlapping rejection:**
   - Modify a target file after capturing JSON diagnostics (or inject mismatched
     `original_sha256` in a unit test) across a multi-file fixture; assert
     non-zero exit, clear stale-edit diagnostic, and **zero** writes to any
     file (including valid sibling files).
   - Construct two overlapping edits on one file (and across two edits in one
     multi-edit fix); assert non-zero exit, conflict diagnostic, and **zero**
     partial writes.
4. **Judgment deferral:** Include a `requires_review` / non-mechanical break
   (e.g., `LC1` or `L10.0`) alongside a mechanical `L7.12` break; confirm the
   mechanical fix applies cleanly while the judgment item remains untouched and
   points to the matching section of [the migration guide](../migration/language.md).
