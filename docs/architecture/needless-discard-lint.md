# L8.2 Needless-`discard` Measurement and Lint

> Status — implemented. Reviewed at `357a15a37`.

## Measurement Corpus

Measured before adding any lint rule, skipping worktree/build/cache directories (`.git`, `.crux`, `.wt`, `.claude`, `.agents`, `out`, `target`, `build*`):

| Corpus | `.agni` Files | Total `discard` Statements (Denominator) | Confirmed Needless Non-Result Calls | Confirmed Needless `discard try ...` | Mixed-Name Ambiguous Calls | Total Confirmed Needless Calls (% of Total) | Upper Bound incl. Mixed-Name Calls | Required `Result` Calls | Early Drop `discard move` | Bare Identifier / Borrow Silence | Unresolved / Other |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `stdlib/std` | 308 | 1,307 | 221 (16.9%) | 144 (11.0%) | 194 (14.8%) | **365 (27.9%)** | 559 (42.8%) | 249 (19.1%) | 84 (6.4%) | 143 (10.9%) | 272 (20.8%) |
| `agni-packages/packages` | 325 | 3,210 | 490 (15.3%) | 147 (4.6%) | 664 (20.7%) | **637 (19.8%)** | 1,301 (40.5%) | 874 (27.2%) | 262 (8.2%) | 459 (14.3%) | 314 (9.8%) |
| `vortex-crux` | 531 | **9,319** | 4,535 (48.7%) | 57 (0.6%) | 1,621 (17.4%) | **4,592 (49.3%)** | 6,213 (66.7%) | 2,067 (22.2%) | 365 (3.9%) | 153 (1.6%) | 521 (5.6%) |

Key finding: `vortex-crux` holds **9,319** `discard` statements across 531 `.agni` files (matching the roadmap estimate of `~9.3k`). At least **49.3%** (4,592 sites) — and up to **66.7%** (6,213 sites) once method receivers with shared names like `poll`, `insert`, `remove`, `close`, and `retire_*` are resolved by receiver type — discard non-`Result` calls where `discard` is already unnecessary under `Stmt::Expression` rules (`E0301` only checks `type.contains_result()`).

## Representative Examples

- **Needless non-result calls**:
  - `stdlib/std`: `fmt.agni:335` (`discard self.fmt_begin();`), `fmt.agni:336` (`discard self.fmt_float(...);`), `context.agni:428` (`discard st.cv.wait_timeout(...);`)
  - `agni-packages`: `rhift/src/gpu_alloc.agni:120` (`discard self.metas[si].alloc.free(pf.handle);`), `rhift/src/core.agni:1237` (`discard self.pin_resource(...);`)
  - `vortex-crux`: `kiln/src/audio/os_audio.agni:978` (`discard eng.read_null_mix_rms(1024);`), `vortex_worldgen/src/city_planner.agni:2084` (`discard s.node_x.pop();`)
- **Needless `discard try ...` (unwrapped non-`Result` value)**:
  - `stdlib/std/archive/tar.agni:1214`: `discard try apath::resolve_confined_target(...);` (`try` unwraps `Result`, leaving non-`Result`)
- **Required `Result` discards (`E0301` without `discard`)**:
  - `stdlib/std/test.agni:19`: `discard io::print("crux-test-skip ");`
  - `vortex-crux/kiln/src/audio/os_audio.agni:186`: `discard fs::create_dir_all(dir.view());`
- **Intentional ownership / borrow boundaries (kept lint-clean)**:
  - `stdlib/std/context.agni:664`: `discard move hook;` (`Expr::Move` early drop on non-`Copy` / `Drop` value)
  - `rhift/capi/src/d3d12_stub.agni:52`: `discard self;` / `let r = &x; discard r;` (`Expr::Name` on borrowed reference/view)

## Implementation (`src/lint.cpp`)

`Linter::check_needless_discard` inspects explicit source `Stmt::Discard` statements when `--lint` is enabled:

1. **Flags (`W0928`)** any `discard <expr>;` whose resolved expression type does not contain a `Result` (`!type.contains_result()`) or linear value (`!type.contains_linear()`), attaching a mechanical empty-string fix removing `"discard "` when no comment sits between `discard` and `<expr>`.
2. **Allows** required `Result` discards (`type.contains_result()`), composite types containing a `Result`, early non-`Copy` / `Drop` destruction (`discard move x`), reference/borrow termination (`discard r`), `_`-silenced non-result bindings (`let _unused = ...`, `fn f(_p: T)`), and comment suppressions (`allow(w0928)`, `allow(needless_discard)`, `intentional`, etc.).
3. **Preserves `E0301`** unconditionally in the type checker and borrow checker whenever an unhandled `Result` appears in statement expression or `let _ = ...` position.

## Verification

- Tests in `tests/test_l8_2_discard_lint.py` registered as `l8-2-discard-lint` in `CMakeLists.txt`, alongside `ld033-error-trace` and `l5-4-contract-cards`.
