# L5.3 — Declaration-Only Std Loading

> Status — implemented. Reviewed at `a6b621128`.

The [driver](../../src/driver/ModuleLoad.cpp) selects declaration-only loading. [Opening a unit](../../src/modules/OpenUnit.cpp) applies it to eligible standard library imports. Links to retired files below refer to the reviewed revision.

[The parser](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/parser.cpp), [the module loader](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/modules.cpp), [the typechecker](../../src/Checker.cpp), [the borrow checker](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/borrowing.cpp), [the CLI driver](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/main.cpp), and [the stdlib snapshot](../../src/cache/snapshot/SnapshotWriter.cpp) skip parsing, typechecking, and borrow-checking concrete, non-`const fn`, non-generic `shipped_std` function bodies during `agni check`. This implements L5.3 in [the language simplification roadmap](language-simplification-roadmap.md) alongside [L5.2 export indexing](export-index.md).

## Mechanism

1. **Balanced `{..}` body skipping in the parser (`src/parser.cpp`).**
   - `parse_decl_only(Source&, const std::vector<Token>&, SyntaxLayout*)` enables `decl_only_bodies` inside `Parser`.
   - For concrete, non-generic, synchronous, non-`const fn`, non-destructor functions and methods (`decl_only_skippable(f)`: `!f.const_fn`, `type_parameter_names.empty()` covering explicit `f.generics` and implicit/explicit generic owner params, `f.generics.empty()`, `f.owner_generics == 0`, `f.owner_bounds.empty()`, `!f.async_function`, `!f.generator`, `!f.closure`, `!f.test`, `!f.bench`, `f.c_abi == Function::CAbi::None`, `!f.builtin`, `f.destructor_target.empty()`, `!f.conformance_statement`, `!f.method_type`, `f.name != "main"`), `try_skip_decl_only_body` consumes balanced `{..}` tokens, replaces `f.body` with an empty `Stmt::Block`, stores the `{..}` span in `f.lazy_body`, and sets `f.body_portable = false`.
   - While scanning skipped tokens, `try_skip_decl_only_body` preserves synthetic import flags (`layout_query_used`, `text_literals`, `c_text_literals`) and falls back cleanly to normal `block()` parsing if braces are unbalanced, `..` / `..=` range operators appear (avoiding spurious `$Range` / `$RangeInclusive` imports or cycles), closure literals (`fn(` / `fn[` / `fn<`) appear (preserving `$closureN` lifting), `$"..."` interpolated strings appear, or `@build` / `@target` directives appear inside the body.
   - `Parser::lazy_body` / `parse_lazy_body` handles re-parsing `decl_only` skipped bodies (`!f.body_portable`) via `body_module_side_effects_clear(mark)` while preserving existing strict `body_unchanged(mark)` validation for `BodySkips` (`f.body_portable == true`).
2. **Non-root `shipped_std` gating & daemon cache isolation (`src/modules.cpp`).**
   - `load_program(..., bool decl_only_std)` (declared in [crux.hpp](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/crux.hpp)) and `load_program_decl_only_std(...)` set `Loader::decl_only_std`.
   - In `Loader::lex_and_parse`, `Loader::fetch`, `Loader::open_unit`, and `Loader::peek_export_summary`, `decl_only` applies strictly when `decl_only_std && shipped_std` (`candidate.is_std` / `req.shipped_std`), leaving the user entry module (`program.units[0]`) and non-std package units full-parsed.
   - Decl-only ASTs are never written to `daemon_store_module_ast` (`!decl_only` guard), ensuring cached daemon ASTs remain complete for full builds.
3. **Checker, borrow checker, and CLI driver wiring (`src/checker.cpp`, `src/borrowing.cpp`, `src/main.cpp`).**
   - In [the CLI driver](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/main.cpp), `decl_only_std` is enabled for `command == "check"` when `!doc_check && !doc_command && !check_conventions && !lint_check && std_root.empty() && layout_path.empty() && panic_gate.entries.empty() && panic_gate.allowlist_path.empty()`, and kept `false` for `build`, `--std-root`, lint/doc/layout/panic modes, and `std.cxmod` snapshot publishing. `timings.counters.bodies_unparsed` is populated in `check` as well as `build`.
   - In [the typechecker](../../src/Checker.cpp), `check_body` and `check_plain_body` return early when `unit.shipped_std && f.lazy_body.end != 0`, keeping `const fn`, generic functions/methods, `async fn`, `gen fn`, and destructors checked while avoiding `bodies_checked` increments on skipped std bodies.
   - In [the borrow checker](https://github.com/willramanand/agni/blob/a6b6211283a6c2572bb8ec8dbfb9581ab99c7bbf/src/borrowing.cpp), `check_borrows`'s `check_fn` skips `unit.shipped_std && function.lazy_body.end != 0` cleanly (clearing `replaces_parameters` / `replacement_spans`), matching `rv_eligible_method`.
4. **Snapshot serialization guard (`src/cache/snapshot/snapshot_writer.cc`).**
   - `SerializeStdSnapshot` refuses any unit whose `Module::functions` or `Module::synthesized_methods` contains a function with either `f.lazy_body.end != 0` or `f.summary_skipped`, preventing partial decl-only units from being published to `std.cxmod`.

## Measured Results

Measured cold with `agnic check|build --no-incremental --no-daemon --timings` and `AGNI_STD_SNAPSHOT=off` on `import std::uuid::Uuid;`:

- `agnic build` (full parse & check): `modules_checked = 25`, `bodies_unparsed = 0`, `bodies_checked = 882`, `std_bodies_checked = 881`, `std_borrow_runs = 881`, `borrow_work = 392440`.
- `agnic check` (decl-only std): `modules_checked = 25`, **`bodies_unparsed = 497`**, `bodies_checked = 385`, **`std_bodies_checked = 384`** (`-56.4%`), **`std_borrow_runs = 384`**, **`borrow_work = 178492`** (`-54.5%`).
- `agnic build` warm snapshot: `std_snapshot_hit = 1`, `modules_checked = 1`, `std_bodies_checked = 0`.
- C++ frontend closure check (`load_program_decl_only_std` on `std::uuid::Uuid`): exact `Module::imports` and function-count parity across all `25` units (`0` spurious `$Range` imports, `0` dropped `$closureN` functions), `100%` `parse_lazy_body` reparse success across skipped std bodies, and `SerializeStdSnapshot` refusal verified in [the L5.3 test suite](../../tests/integration/test_modules_and_stdlib.py).
