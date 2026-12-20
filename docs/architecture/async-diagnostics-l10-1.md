# L10.1 & L9.3 — Async Diagnostics (D6.9) and Backend Safety Matrix (N12)

> Status — implemented. Reviewed at `376f892aa`.

## L10.1 — Async Parse Diagnostics and Recursion Hint

Design note for **L10.1** ([roadmap](language-simplification-roadmap.md#8-phase-6--async-concurrency), D6.9).

### Changes

1. **Supported syntax forms parsed as `E0901` (`not yet supported`, [src/parser.cpp](https://github.com/willramanand/agni/blob/376f892aa3b9285c12174d574d25b609dce09895/src/parser.cpp)):**
   - `async fn` / `unsafe async fn` / `async gen fn` / `gen fn` inside `interface` bodies (`require` signature + `;` / default `{ .. }` block parsed cleanly before reporting `E0901`, preventing misleading `E0003` syntax cascades and poisoning cleanly via `recover_member` + `recover`).
   - `async fn(...)` / `async [gen] fn [move ...](...)` / `new async fn(...)` closure expressions (`closure_literal` parses capture lists, parameter lists, and bodies before emitting `E0901`).
   - Top-level and receiver `async gen fn` declarations (`pub` / `unsafe` / `@task::..` annotations recognized; body parsed before reporting `E0901` so cursor recovery stays clean).
2. **Async recursion workaround hint ([src/async_transform.cpp](../../src/async_transform.cpp)):**
   - Consolidated both `transform_bodies` and `async_transform_instance` recursive frame error sites into `fail_recursive_async(...)`, keeping the `E0901` diagnostic code while attaching a structured `related` note recommending the manual state machine workaround (`struct` + `impl task::Operation` with explicit heap-allocated storage via `new`).

### Verification

- [tests/test_l10_1_async_diag.py](../../tests/test_l10_1_async_diag.py) (`ctest -R l10-1-async-diag`): verifies `E0901` (and zero `E0003`) across p03/p05/p08 forms, schema-1.2 validation, and the `"manual state machine"` note in both JSON and human output.

## L9.3 — Backend Safety-Check and Cleanup Matrix (N12)

[tests/test_l9_3_backend_matrix.py](../../tests/test_l9_3_backend_matrix.py) (`ctest -R l9-3-backend-matrix`) executes runtime probes driven by dynamic `getenv("L93_BAD")` inputs across `fast_x64` (`--backend=fast --opt-level=0`), LLVM debug (`--backend=llvm --opt-level=0`), and LLVM opt (`--backend=llvm --release`), asserting `timings.json` `fast_cgus` / `llvm_cgus` counts so no `fast_x64` cell silently falls back to LLVM:
- Safe-language checks (`bounds_check` `P0006`, `integer_overflow` `P0001`, `shift_overflow` `P0003`): verified active across all 3 backends including LLVM `-O2` `--release`.
- Misaligned pointer access (`misaligned_access` `P0008: unsafe precondition violated: alignment`): verified active on `fast_x64`, LLVM `-O0`, and LLVM `-O2 --unsafe-checks=on`.
- Destructor cleanup (`destructor_cleanup`): verifies LIFO drop order on normal return (`219`) and early `fails`/`try` error exit (`3219`) across all 3 backends.
