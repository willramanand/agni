# L11.4 Part 1 — Read-only migration agent pack diagnostic sweep

> Status — implemented. Reviewed at `0e2a4e71c`.

Read-only baseline sweep for L11.4 recorded against [language-simplification-roadmap.md](language-simplification-roadmap.md) using the [AGENT-BRIEF.md](../migration/AGENT-BRIEF.md) runbook and [language.md](../migration/language.md). Zero files were modified inside `C:\repos\agni-packages`.

## 1. Pinned revisions & toolchain

| Artifact | Value |
|---|---|
| `cairn` compiler/toolchain rev | `0e2a4e71c` (`agni 0.4.1-prototype`, `agnic 0.4.1-prototype`) |
| `agni-packages` rev | `2d262258` |
| Target packages swept | `packages/rhift`, `packages/veyl`, `packages/weft`, `packages/syn` |
| Target triple | `windows-x64` (`x86_64-pc-windows-msvc`), `--offline --cache-dir %TEMP%\l114-trial` |

## 2. Diagnostic summary per package

### 2.1 Direct read-only sweep (`agni check` / `agni migrate --dry-run` / `agni fix --migrate all --dry-run`)

| Package | Manifest | `agni check` exit | Stage reached | Diagnostics by code | `agni fix --migrate all` |
|---|---|---|---|---|---|
| `rhift` | `crux.toml` | `1` (`error`) | Manifest / lockfile load | `1x PKG0007` (`crux.lock is not format 3`) | Blocked by `PKG0007`; `agni migrate --dry-run` reports 3 steps (`crux.toml`, `crux.lock`, `.gitignore`) |
| `veyl` | `crux.toml` | `1` (`error`) | Manifest / lockfile load | `1x PKG0007` (`crux.lock is not format 3`) | Blocked by `PKG0007`; `agni migrate --dry-run` reports 3 steps (`crux.toml`, `crux.lock`, `.gitignore`) |
| `weft` | `agni.toml` | `1` (`error`) | `syntax: failed` (`types: not_run`, `ownership: not_run`) | `55x E0110` (`fixes=0`, `rule=None`, `migration_id=None`) | `applied_fixes=0`, `deferred=55` (`--test --lint`: identical `55x E0110`) |
| `syn` | `agni.toml` | `1` (`error`) | `syntax: passed`, `types: failed` (`ownership: not_run`) | `4x E0100` (`rule=resolution.unknown-type`, `fixes=0`, `migration_id=None`); `--test --lint`: `6x E0100` | `applied_fixes=0`, `deferred=4` (`src/directory.agni` 3x + `src/secret.agni` 1x; `--test` adds `secret.agni:366` + `directory.agni:442`) |

### 2.2 Breakdown of compiler diagnostics

- **`weft` (`55x E0110`)**:
  - `30x` missing extracted `L5.7` package imports under `std::validate` (`std::validate`, `Validate`, `ValidationErrors`, `ValidationIssue`, `validate`, `validate_fields`, `Email`, `FloatRange`, `Length`, `NonBlank`, `OneOf`, `Positive`, `Range`, `TrimmedLength` across `advice.agni`, `binding.agni`, `config.agni`, `controller.agni`).
  - `12x` missing extracted `L5.7` package imports under `std::http::conditional` (`openapi.agni:62`, `static_files.agni:9..19`).
  - `2x` missing extracted `L5.7` package imports for `std::http::h3` (`h3.agni:6`).
  - `2x` missing extracted `L5.7` package imports for `std::net::quic` (`h3.agni:10`).
  - `6x` `L5.5` symbol removal: `module 'std.io.error' declares no symbol 'Error'` (`router.agni:30`, `advice.agni:19`, `auth.agni:40`, `static_files.agni:26`, etc.).
  - `3x` `L5.5` symbol removal: `module 'std.json.error' declares no symbol 'Error'` (`advice.agni:21`, `testkit.agni:28`, etc.).
- **`syn` (`4x E0100` base / `6x E0100` with `--test --lint`)**:
  - `unknown type 'io::Error'` (`L5.5` rename `io::Error` -> `io::IoError`): `src/directory.agni:43`, `207`, `226`, `442` (`test`) and `src/secret.agni:84`, `366` (`test`).
- **`rhift` & `veyl` disposable-copy probe (after `agni migrate` + lockfile removal + `agni fetch --offline` in `%TEMP%`)**:
  - Both packages immediately fail at `syntax: failed` with **`1x E0110`** in `rhift/src/slot_table.agni:11`: `cannot find module or symbol import 'std::jobs'` (`L5.7` extracted package `jobs`; `agni fix --migrate all --dry-run`: `applied_fixes=0`, `deferred=1`).
  - Because `veyl` depends on `rhift` (`../rhift`) and module loading aborts on the first `E0110`, downstream type/ownership/lint diagnostics in `rhift`, `rhift/bindings/{d3d12,vulkan}`, and `veyl` remain masked until `L5.7` dependencies are wired.

## 3. Observed migration guide & fix-it gaps

1. **Zero automated `fixes[]` / `migration_id` for `L5.7` (`E0110`) and `L5.5` (`E0100`)**:
   All `55` errors in `weft`, `4`/`6` errors in `syn`, and `1` masked error in `rhift` emit `fixes: []` and empty `migration_id`, so `agni fix --migrate all` applies `0` edits (`applied_fixes: 0`) and falls back to generic `deferred` entries pointing to `docs/migration/language.md` without an anchor (`#L5.5` or `#L5.7`).
2. **`L5.5` search pattern gap for explicit `.error::Error` subpaths**:
   `language.md` (`L5.5`) searches for `(io|json|compress|crypto|saslprep|quic)::Error`, which misses `weft`'s `import std::io::error::Error;` and `import std::json::error::Error;` (`E0110`). Extend the documented search regex to `(std::)?(io|json|...)(::error)?::Error`.
3. **Nested `crux.toml` / `crux.lock` v<3 workflow in `rhift` & `veyl`**:
   `agni migrate` renames `crux.toml` and `crux.lock` cleanly, but `agni check` and `agni fix` still reject the renamed pre-format-3 lockfile (`PKG0007`), requiring manual lock removal plus `agni fetch` and separate `agni migrate` invocations on nested path dependencies (`rhift/bindings/d3d12/crux.toml`, `rhift/bindings/vulkan/crux.toml`). Add this multi-manifest + lock-refresh note to `AGENT-BRIEF.md` Step 1.4.
4. **Early `syntax: failed` / `types: failed` bailout hides downstream `L-OWN` / `L10` / `W09xx` items**:
   None of the four consumers reached ownership or safety-lint verification in a single pass. Post-audit migration will require at least two passes per package: (1) manifest/lock migration + `L5.7` package dependency wiring + `L5.5` error renames, then (2) `agni fix --migrate all` + `agni check --lint --test` + `agni test` once imports and types resolve.
