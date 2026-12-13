# L8.1 Papercuts — Part 1 (Project Tooling, Formatter, Lockfile)

> Status — implemented. Reviewed at `a28c0d71a`.

Part 1 implements `check --target T --test`, `check --lint` / `lint`, formatter long-line wrapping/idempotence, and canonical LF lockfile writes. Part 2 (`slice::eq` inference, `u8` ASCII import rule) is deferred until `src/checker.cpp` and `stdlib/std/` unlock.

## 1. `check --target <T> --test` (`src/project_main.cpp`)
- **Problem**: `clynx check --target <T> --test` forwarded `--test` to the root package only and ignored integration test programs under `tests/*.cx`, allowing invalid test programs to pass `check`.
- **Fix**: Extracted `collect_tests_cx`, `package_test_alias`, and `make_test_program_graph` shared by `test`, `check`, and `lint`. After checking the root package under `--target <T>`, `check --test` checks every top-level `tests/*.cx` program against `<T>` via `compile_into(..., checking=true)`, reporting failures in `tests[]` and returning nonzero exit code.

## 2. `check --lint` and `lint` covering `tests/` (`src/project_main.cpp`)
- **Problem**: `clynx check --lint` skipped `tests/*.cx`, and `clynx lint` was not routed as a check alias.
- **Fix**: Routed `clynx lint` alongside `clynx check` with `lint_check = true`, and ran all `tests/*.cx` programs whenever `check_tests || lint_check` so lint violations in `tests/` surface identically in text and JSON reports.

## 3. Formatter long-line handling & idempotence (`src/formatter.cpp`, `tools/fmt-cx/writer.cx`)
- **Problem**:
  - Delimited lists ignored inline trailing tokens up to `{`/`;` (causing >100-column function signatures to stay unwrapped).
  - Multi-argument generic angle lists (`<A, B, ...>`) and `if`/`while` / binary `&&`/`||` logical chains never wrapped when exceeding `line_width`.
  - `fmt-cx` `Cursor::logical` re-lexed split `>>>` tokens mid-token in `same_signature`.
- **Fix**:
  - Add token-only `inline_tail_width` (with `Multiline` comma reservation so Pass 1 and Pass 2 agree deterministically).
  - Enable `line_width` wrapping for multi-argument `AngleOpen` (`<...>`) and `&&`/`||` chains (`Control` and statement expressions) in both `src/formatter.cpp` and `tools/fmt-cx/writer.cx`.
  - Track active split token boundaries in `writer.cx` `Cursor::logical` so `>>>` signatures round-trip cleanly.

## 4. Canonical LF lockfile line endings (`src/project.cpp`)
- **Problem**: Lockfile text serialization and `fetch` / `migrate` early-return paths could leave CRLF (`\r\n`) bytes on disk when an existing `clynx.lock` or migrated `crux.lock` carried Windows line endings.
- **Fix**: Added `normalize_lf` to `text(const toml::table&)` and repaired any `\r` line endings during `resolve(..., prepare=true, locked=false)` and `migrate` (non-dry-run), keeping repeated `fetch`/`update` runs byte-identical and LF-only.

## Verification
- `tests/test_l8_1_papercuts.py`: cross-target/host `check --target <T> --test`, `check --lint` & `lint` on `tests/*.cx`, formatter long-line wrapping + 2-pass idempotence (signatures, generics, `&&`/`||`, `if` conditions, nested calls), and `clynx.lock` LF normalization + rewrite idempotence.
- Existing suites: `formatter`, `project-tool-0..2`, `check_doc_links.py`, `check_rationale.py`.
