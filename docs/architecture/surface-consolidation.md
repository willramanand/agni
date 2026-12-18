# Surface consolidation (L7.12)

> Status — proposed. Reviewed at `5728c2426`.

Design note for **L7.12** ([roadmap](language-simplification-roadmap.md#4-phase-1--foundational-simplification),
[design D1.5](language-simplification-design.md#d15-surface-consolidation-l712-was-07s-89)).
Implements the consolidation recommendations from
[A7 §7 #8–9](lang-review/07-concept-inventory-docs-diagnostics.md) once **L3.3**
(`fixes[]` and diagnostic rules) and **LC2** (sealed lang items) are ready.

## Problem

Four surface inconsistencies remain from pre-consolidation stages:

1. **Redundant `pub(std)` visibility (816 sites).** Spec §4 defines the shipped
   standard library as a single package, so `pub(std)` duplicates `pub(pkg)`.
   Maintaining both adds `Module::std_only`, `refuse_std_only`, snapshot
   serialization, and separate E0111 checks (`src/parser.cpp`, `src/modules.cpp`,
   `src/checker.cpp`, `src/lint.cpp`, `src/std_snapshot.cpp`), while `pub(std)`
   also diverges arbitrarily by disallowing struct fields.
2. **Stale reserved words (`public`, `spawn`, `tasks`).** All three are in
   `reserved_word` (`src/parser.cpp:25-34`), blocking ordinary user identifiers.
   `public` is already rejected with E0003 (`src/parser.cpp:753`), while `spawn`
   and `tasks` only parse to E0901 unimplemented stubs (`src/parser.cpp:3496, 4286`);
   future structured concurrency (`async let`) is designed separately.
3. **Codegen hint keywords (`inline`, `noinline`).** Spec §13 defines `inline`
   and `noinline` as pure optimization requests with no safety or ABI semantics.
   Under the surface rule (semantic contracts use keywords/bounds; build/codegen/link/layout
   hints use `@ns::name` annotations), they belong in `@codegen::inline` and
   `@codegen::noinline` alongside `@codegen::target_feature` (`src/annotations.cpp:119`).
4. **Construct lang items gated on manual imports.** `gen fn` requires an explicit
   `import std::iter;` or fails with E0901 (`src/checker.cpp:19473-19479`), and
   `size_of`, `align_of`, and `offset_of` require importing `std::memory`
   (`src/checker.cpp:2423-2437, 18615-18628`), unlike string literals, `Range`,
   and `RangeInclusive` which resolve through `LangItem` (`src/lang_items.hpp`,
   `src/parser.cpp:5316-5324`).

*(Note: removing redundant `ref` on `Fn` bounds is tracked separately under
L7.10 in Phase 4 and L-OWN.6 in Phase 2.)*

## Approach

### 1. Delete `pub(std)` in favor of `pub(pkg)`

- **Migration diagnostic + fix-it:** In `Parser::visibility` (`src/parser.cpp:780-792`),
  keep recognizing `pub(std)` only to emit a targeted migration diagnostic
  (for example, E0003 with rule name and a L3.3/L11.2 mechanical `fixes[]` edit
  replacing `pub(std)` with `pub(pkg)`).
- **Sweep:** Replace all ~816 `pub(std)` occurrences across `stdlib/std/` and
  tests with `pub(pkg)`. (Note: `pub(pkg)` works on top-level declarations,
  methods, and struct fields, and already enforces package-only visibility and
  rejects `pub import` re-exports in `src/modules.cpp:1438-1449`.)
- **Cleanup:** Remove `std_only`, `is_std_only`, `add_std_only`, and
  `refuse_std_only` from `src/crux.hpp`, `src/parser.cpp`, `src/modules.cpp`,
  `src/checker.cpp`, `src/lint.cpp`, and `src/main.cpp` (line 1811), and bump
  the std snapshot format version in `src/std_snapshot.cpp` to drop
  `m.std_only` serialization.

### 2. Unreserve `public`, `spawn`, and `tasks`

- **Lexer/parser:** Remove `"public"`, `"spawn"`, and `"tasks"` from
  `reserved_word` in `src/parser.cpp:25-34` (and `"public"` from `valid_alias`
  in `src/project.cpp:3228`) so they are valid identifiers
  (`let public = 1;`, `fn spawn()`, `struct tasks`).
- **Contextual `public` migration diagnostic:** Keep a lookahead check in
  `Parser::visibility` when `at("public")` is followed by a declaration starter
  (`fn`, `struct`, `enum`, `const`, `type`, `static`, `interface`, `unsafe`,
  `async`, `gen`, `c`, `reflect`, `ref`, `linear`, `extern`, `export`, `@`) to
  report the migration diagnostic (`"use 'pub' to expose a declaration"`) with
  a mechanical `fixes[]` replacement `"pub"`, while permitting `public` as an
  ordinary identifier everywhere else.
- **Stub removal:** Remove the `spawn` expression error branch
  (`src/parser.cpp:3496`) and the `tasks` statement error branch
  (`src/parser.cpp:4286-4294`), remove `diagnostic_rules::task_group` (or keep
  only if retired via registry policy in `src/diagnostic_rules.hpp` /
  `src/diagnostic_index.inc`), and remove `"spawn"` from `spaced_words` in
  `src/formatter.cpp:309`. Update editor grammars (`editors/tree-sitter-agni/`,
  `editors/vscode/`, `editors/zed/`).

### 3. Move `inline` / `noinline` to `@codegen::inline` / `@codegen::noinline`

- **Annotations:** Add `{"codegen", "inline", Function, Argument::None, {}, "fn declarations", Function}`
  and `{"codegen", "noinline", Function, Argument::None, {}, "fn declarations", Function}`
  to `table` in `src/annotations.cpp`. Reject attaching both on the same
  function with `E0803` (matching `@task::local` / `@task::no_share` at
  `src/parser.cpp:5169-5172`).
- **Parser + migration diagnostic:** Remove `"inline"` and `"noinline"` from
  `reserved_word` (`src/parser.cpp:32`), `user_annotation_attachable`
  (`src/parser.cpp:1536`), and `later` (`src/parser.cpp:5143`). In declaration
  parsing (`src/parser.cpp:4436-4442`, `5087`), when `inline` or `noinline`
  immediately precedes `fn` (or `const`/`async`/`gen`/`unsafe` + `fn`), emit a
  migration diagnostic with a mechanical `fixes[]` rewrite to
  `@codegen::inline` / `@codegen::noinline` (moving it before any modifiers /
  `pub`). Populate `f.inline_hint` from the `@codegen::inline` /
  `@codegen::noinline` annotations so `checker.cpp`, `build_cache.cpp`,
  `codegen/instances.cpp`, `lowering/abi.cpp`, `lowering/module.cpp`, and
  `std_snapshot.cpp` retain identical backend behavior.
- **LSP, docs, editors, sweep:** Update `src/lsp/features_completion.cpp:1255`,
  `features.toml` (`inline_hints`), `docs/Agni_Language_Spec.md` (§13, §20),
  `docs/manual/`, `docs/migration/language.md`, `editors/`, and sweep `stdlib/`
  and `tests/` (leaving `src/c_header.cpp:57`'s C keyword list unchanged).

### 4. Resolve construct lang items without import (`gen fn`, `size_of` / `align_of` / `offset_of`)

- **`gen fn` (`LangItem::Iterator`):** Track `generator_used` in `Parser`
  alongside `range_value_used` (`src/parser.cpp:5315-5324`) and emit a hidden
  non-identifier import for `lang_item_spec(LangItem::Iterator).path` (e.g.
  `"$Iterator"`), or auto-load `LangItem::Iterator`'s unit in `ModuleLoader`.
  `Checker::generator_next_method` (`src/checker.cpp:19473`) then finds
  `program.lang_interface(LangItem::Iterator)` without requiring
  `import std::iter;`. Explicit `import std::iter;` remains required only if
  user code names `Iterator` directly.
- **`size_of` / `align_of` / `offset_of` (`BuiltinFamily::Memory`):** Keep
  `memory::size_of`, `memory::align_of`, `memory::offset_of`, and explicit
  `import std::memory::size_of` working as today, and also resolve unqualified
  `size_of<T>()`, `align_of<T>()`, and `offset_of<T>(.field)` without a manual
  `import std::memory;` by auto-loading `std.memory.core` (`src/builtin_roles.hpp:20`)
  in `Parser` / `ModuleLoader` when a call with those names has no shadowing
  local or imported binding. Preserve ordinary lexical shadowing when a module
  defines or imports its own `size_of` / `align_of` / `offset_of`, and keep
  unrelated `Unknown<T>()` calls on the `E0100` missing-import path.

## File map

| Area | Files | Change |
| --- | --- | --- |
| Parser & AST | `src/parser.cpp`, `src/crux.hpp` | Unreserve 5 keywords, migration diagnostics for `pub(std)` / `public` / `inline` / `noinline`, remove `spawn` / `tasks` stubs, drop `std_only`, map `@codegen::inline`/`noinline` to `inline_hint`, record hidden `Iterator` / `std.memory.core` demand |
| Annotations & registry | `src/annotations.cpp`, `src/diagnostic_rules.hpp`, `src/diagnostic_index.inc`, `src/lang_items.hpp`, `src/builtin_roles.hpp` | Add `@codegen::inline` / `@codegen::noinline`, register migration/conflict rules, add `$Iterator` alias if needed |
| Module loading, driver & checking | `src/modules.cpp`, `src/checker.cpp`, `src/lint.cpp`, `src/main.cpp`, `src/project.cpp`, `src/std_snapshot.cpp` | Remove `std_only` checks (`refuse_std_only` in `modules.cpp`/`main.cpp`) and serialization (bump snapshot version), unreserve `"public"` in `project.cpp` `valid_alias`, auto-load `Iterator` and `std.memory.core` lang items, preserve shadowing |
| Formatter & LSP | `src/formatter.cpp`, `src/lsp/documents.cpp`, `src/lsp/features_completion.cpp`, `src/lsp/features_actions.cpp` | Remove `spawn` spacing rule, remove `refuse_std_only`, update keyword completion and code-action fix-its |
| Standard library & tests | `stdlib/std/**/*.agni` (~816 `pub(std)` sites), `tests/test_compiler.py`, `tests/test_fmt_cx.py`, `tests/test_lsp.py`, `tests/test_diagnostic_parity.py`, `tests/test_features.py` | Sweep `pub(std)` → `pub(pkg)` and `inline`/`noinline` → `@codegen::*`, test unreserved identifiers, migration diagnostics, fix-its, and import-free `gen fn` / `size_of` / `align_of` / `offset_of` |
| Docs, inventory & editors | `features.toml`, `docs/Agni_Language_Spec.md`, `docs/manual/*`, `docs/migration/language.md`, `editors/tree-sitter-agni/*`, `editors/vscode/*`, `editors/zed/*` | Update spec/manual/inventory/migration guide and syntax grammars/highlights |

## Verification

1. **Migration & negative diagnostics:** Verify old spellings (`pub(std)`,
   declaration-leading `public`, `inline fn`, `noinline fn`, conflicting
   `@codegen::inline` + `@codegen::noinline`) emit the expected diagnostic codes
   and non-empty mechanical `fixes[]` in JSON 1.2 and editor code actions.
2. **Unreserved identifiers:** Compile and format programs using `public`,
   `spawn`, `tasks`, `inline`, and `noinline` as local variable, parameter,
   field, struct, and function names.
3. **Import-free construct resolution:** Check and run `gen fn` and
   `size_of<T>()` / `align_of<T>()` / `offset_of<T>(.f)` without `std::iter` or
   `std::memory` imports, plus shadowing tests where user code defines `size_of`.
4. **Snapshot, cache & suites:** Rebuild std snapshot, verify cold vs warm vs
   snapshot-off parity, run `agni fix --migrate` sweep on `stdlib/std/`,
   `agni-packages`, and `vortex`, and run:
   - `ctest --test-dir BUILD -LE "debugger-ext|perf-target" --no-tests=error --output-on-failure`
   - `python -I scripts/check_doc_links.py`, `python -I scripts/check_rationale.py`,
     and `features-inventory` / `doc-examples-std` gates.
