# L5.1a — Std Import Hygiene

> Status — implemented. Reviewed at `aa37d6d98`.

`stdlib/std` separates external user convenience facades (`std::memory`, `std::collection`, `std::io`, `std::crypto::kdf`, etc.) from internal leaf implementations so importing a leaf such as `std::uuid::Uuid` or `std::crypto::kdf::pbkdf2` does not compile and typecheck unrelated subsystems. This implements L5.1a in [the language simplification roadmap](language-simplification-roadmap.md).

## Rules

1. **Internal imports target leaves, not facades.** Non-facade modules under `stdlib/std/` import defining leaf modules directly rather than importing pure re-export facades (`own_decls == 0` with `pub import`) or re-exported symbols through them.
2. **Facade modules stay external API boundaries.** Every existing public facade (`24` existing facades plus `std::crypto::kdf`) keeps its `pub import` re-exports intact so external user code requires zero migration.
3. **KDF algorithm isolation.** `std::crypto::kdf` is split into three independent leaves under `stdlib/std/crypto/kdf/`:
   - `std::crypto::kdf::argon2` (`Argon2`, `Params`, `argon2`, `argon2_using` over `std::sys::vendor::argon2`)
   - `std::crypto::kdf::pbkdf2` (`pbkdf2` over `std::sys::vendor::awslc` and `std::crypto::hmac`)
   - `std::crypto::kdf::scrypt` (`ScryptParams`, `scrypt` over `std::sys::vendor::awslc`)
   `std::sql::pg::auth` imports `std::crypto::kdf::pbkdf2` directly (avoiding `libargon2` / `alloc_ref`), while `std::crypto::password` imports `std::crypto::kdf::argon2`.
4. **Minimal OS clock leaf (`std::sys::wall`).** `wall_unix_time` and `wall_local_calendar` live in the zero-std-dependency `std::sys::wall` leaf (`stdlib/std/sys/wall.agni`), so `std::time::system` and `std::uuid` no longer pull `std::sys::windows` / `std::sys::posix`, `cmdline`, `path`, `ffi`, `ffi::cstr`, or `utf16`.
5. **Core leaf consolidation.** Helper-only / leaf-tied definitions (`FrozenList` in `std::collection::array_list`, `Crc32` / `crc32` in `std::hash`, `SliceMut` sort helpers in `std::slice`, and float lookup tables in `std::string::float`) live with their defining leaf while keeping compatibility exports in `std::collection::frozen`, `std::hash::crc32`, and `std::slice::sort`.

## Compiler Lint Enforcement

`src/lint.cpp` (`std_facade_imports`) enforces rule 1 under `--lint`:

- Builds the set of pure facade units (`std` or `std.*` modules with zero own item declarations and at least one `pub import`) and known unit names across `program.units`.
- For every non-facade `std` unit, checks each written import declaration (`imp.path`) against `facade_names` (direct whole-facade import) and, when `imp.path` is not itself a module unit, against its parent module prefix (`facade::Symbol` import).
- Emits `W0922` (`std module must import leaf modules directly instead of facade ...`), failing builds under `--lint --deny-warnings`.

## Measured Closure Impact

Measured cold with `agnic check --no-incremental --timings` across `windows-x64`, `linux-x64`, and `macos-arm64`:

- `import std::uuid::Uuid; Uuid.nil()` transitive `modules_checked`: **`54` -> `25`** (`<= 25` target met on all three targets).
- `import std::crypto::kdf::pbkdf2;` (`SCRAM` path) transitive `modules_checked`: **`20`** (zero `argon2` or `scrypt` modules loaded, vs `36` via `std::crypto::kdf`).
- Non-pub facade imports inside `stdlib/std/`: **`482` (`123` whole + `359` symbol) -> `0`**, verified across all `311` stdlib `.agni` files on all three targets and enforced by [the L5.1a hygiene suite](../../tests/integration/test_modules_and_stdlib.py) and [std-index](../std-index.md).
