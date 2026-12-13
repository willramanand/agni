# L5.3 — Declaration-Only Std Loading

> Status — accepted. Reviewed at `743e78f5b`.

Part 1 frontend hooks (`parser.cpp`, `modules.cpp`, `std_snapshot.{hpp,cpp}`); Part 2 `BuildConfig` / `main.cpp` / `checker.cpp` wiring deferred until those files unlock.

[The parser](../../src/parser.cpp), [the module loader](../../src/modules.cpp), and [the stdlib snapshot](../../src/std_snapshot.cpp) support declaration-only parsing of non-root `shipped_std` modules so `check`-mode frontends can skip full AST construction for unreached, non-generic, non-`const` std bodies. This starts L5.3 in [the language simplification roadmap](language-simplification-roadmap.md) alongside [L5.2 export indexing](export-index-l5-2.md).

## Mechanism (Part 1)

1. **Balanced `{..}` body skipping in the parser (`src/parser.cpp`).**
   - `parse_decl_only(Source&, const std::vector<Token>&, SyntaxLayout*)` enables `decl_only_bodies` inside `Parser`.
   - For concrete, non-generic, synchronous, non-`const fn`, non-destructor functions and methods (`decl_only_skippable(f)`: `!f.const_fn`, `type_parameter_names.empty()` covering explicit `f.generics` and implicit/explicit generic owner params, `f.generics.empty()`, `f.owner_generics == 0`, `f.owner_bounds.empty()`, `!f.async_function`, `!f.generator`, `!f.closure`, `!f.test`, `!f.bench`, `f.c_abi == Function::CAbi::None`, `!f.builtin`, `f.destructor_target.empty()`, `!f.conformance_statement`, `!f.method_type`, `f.name != "main"`), `try_skip_decl_only_body` consumes balanced `{..}` tokens, replaces `f.body` with an empty `Stmt::Block`, stores the `{..}` span in `f.lazy_body`, and sets `f.body_portable = false`.
   - While scanning skipped tokens, `try_skip_decl_only_body` preserves synthetic import flags (`layout_query_used`, `text_literals`, `c_text_literals`) and falls back cleanly to normal `block()` parsing if braces are unbalanced, `..` / `..=` range operators appear (avoiding spurious `$Range` / `$RangeInclusive` imports or cycles), closure literals (`fn(` / `fn[` / `fn<`) appear (preserving `$closureN` lifting), `$"..."` interpolated strings appear, or `@build` / `@target` directives appear inside the body.
   - `Parser::lazy_body` / `parse_lazy_body` handles re-parsing `decl_only` skipped bodies (`!f.body_portable`) via `body_module_side_effects_clear(mark)` while preserving existing strict `body_unchanged(mark)` validation for `BodySkips` (`f.body_portable == true`).
2. **Non-root `shipped_std` gating & daemon cache isolation (`src/modules.cpp`).**
   - `load_program_decl_only_std(...)` (declared alongside `parse_decl_only` in [the snapshot header](../../src/std_snapshot.hpp) for Part 1 before Part 2 promotes it into `crux.hpp` / `BuildConfig`) enables `Loader::decl_only_std`.
   - In `Loader::lex_and_parse`, `Loader::fetch`, `Loader::open_unit`, and `Loader::peek_export_summary`, `decl_only` applies strictly when `decl_only_std && shipped_std` (`candidate.is_std` / `req.shipped_std`), leaving the user entry module (`program.units[0]`) and non-std package units full-parsed.
   - Decl-only ASTs are never written to `daemon_store_module_ast` (`!decl_only` guard), ensuring cached daemon ASTs remain complete for full builds.
3. **Snapshot serialization guard (`src/std_snapshot.cpp`).**
   - `serialize_std_snapshot` refuses any unit whose `Module::functions` or `Module::synthesized_methods` still contains `f.lazy_body.end != 0` alongside `f.summary_skipped`, preventing partial decl-only units from being published to `std.cxmod`.

## Measured Part 1 Verification

Verified against Release `crux_frontend.lib` in [the L5.3 test suite](../../tests/test_l5_3_decl_only_std.py):

- `parse_decl_only` falls back cleanly on `..` / `..=` range operators, closures (`fn(` / `fn[` / `fn<`), interpolated strings (`$"..."`), `@build` / `@target`, and keeps `const fn` / generic owners / destructors full-parsed.
- `load_program_decl_only_std` on `std::uuid::Uuid` (`25` units) preserves exact `Module::imports` and function-count parity across all units (`0` spurious `$Range` imports, `0` dropped `$closureN` functions), skips `> 100` `shipped_std` function bodies (`entry` unit `0` unparsed = `0`) with `100%` `parse_lazy_body` reparse success, and `serialize_std_snapshot` returns `std::nullopt`.
- Cold baseline `clynxc check` / `build` with `CLYNX_STD_SNAPSHOT=off` currently parses & checks all `880` bodies (`879` `std_bodies_checked`, `25` `modules_checked`) until Part 2 lands.

## Deferred Scope (Part 2)

Requires editing `src/crux.hpp`, `src/main.cpp`, and `src/checker.cpp` (locked by other lanes during Part 1):

1. Add `bool decl_only_std = false` to `BuildConfig` (in `src/crux.hpp`) and set it in `main.cpp` for `check` (`clynxc check`) while leaving `build` full-parsed (`--no-incremental check` populates `timings.counters.bodies_unparsed` too).
2. In `src/checker.cpp`, skip checking/borrow-checking non-generic `shipped_std` functions when `f.lazy_body.end != 0` (keeping `const fn`, generics, async/gen, destructors, `@runtime::builtin`, and `extern C` checked or lazily parsed on demand).
3. Promote `parse_decl_only` / `load_program_decl_only_std` declarations from `std_snapshot.hpp` into `crux.hpp` and add strict `bodies_unparsed > 0` & `std_bodies_checked` regression assertions to [the L5.3 test suite](../../tests/test_l5_3_decl_only_std.py) plus unit tests in `tests/`.
