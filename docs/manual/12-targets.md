# Targets and `@target`

Platform-specific code in Agni is chosen by declaration, not by a preprocessor. A declaration can carry
`@target::...` conditions; the compiler keeps the ones that match the target it is checking for and drops the
rest before name lookup and type checking. This works like Rust's `#[cfg(target_os = "...")]`, not C's `#ifdef`:
every alternative is still parsed, so a syntax error in Linux-only code fails a Windows build too.

## Mental Model

Think of target selection as a **single structural filter pass** that runs immediately after parsing and before
any name resolution, type checking, or borrow checking:

```text
  source (.agni)
       │
       ▼
  [1. Lex & Parse]          All branches (active and inactive) must be valid Agni syntax.
       │
       ▼
  [2. Target & Build Pass]  Evaluates @target::... and @build::... for the chosen target/profile:
       │                    • Whole-module @target on `module ...;`? If false, module becomes empty.
       │                    • Inactive declarations, imports, blocks, match arms, embeds -> dropped.
       │                    • Inactive enum variants -> payload cleared, discriminant slot kept.
       │                    • Checks @build::feature declarations across ALL branches (even inactive).
       ▼
  [3. Active-Name Check]    Two active definitions of one name (at least one conditional) -> conflict.
       │
       ▼
  [4. Type & Borrow Check]  Sees only the surviving AST for the selected target.
```

Because inactive declarations and block statements vanish before type checking:
- An active function on Linux can call Linux-only imports or pass types that do not exist on Windows, and a
  Windows build never tries to resolve those names or open those imported files.
- Every branch must still parse cleanly as Agni syntax: you cannot put arbitrary tokens or half-closed braces
  inside an inactive `@target::os("linux")` block.
- When you compile or check with `--target <profile>`, you are running steps 2–4 for that target's OS,
  architecture, ABI, pointer width, and C scalar sizes (`c_long`, `c_char`), even from another host OS.

## Why This Design

1. **Structural predicates instead of token-stream `#ifdef`:** C's preprocessor can splice half an `if`
   statement or hide syntax errors in `#if 0` blocks, which makes formatting (`agni fmt`), refactoring, and
   IDE tooling fragile. Parsing the full file first lets `agni fmt` format every platform branch uniformly and
   guarantees every branch is syntactically sound.
2. **No precedence or "fallback" magic:** Stacked `@target::...` conditions combine with logical AND, and
   mutually active definitions always conflict instead of silently picking "the more specific one". Explicit
   disjoint conditions (`@target::not(os("windows"))` or `@target::all(...)`) make it obvious on inspection
   which target gets which definition.
3. **Additive package features:** Cargo/Agni dependency graphs unify features across all dependents of a
   library. If a library could remove a `pub` item when a feature is turned *on* (`not(feature("..."))`),
   enabling a feature in one dependency would break another dependency that expects that `pub` item. Forbidding
   `pub` removal under `not(feature)` keeps feature unification monotonic and safe.
4. **Scoped attachment points:** Allowing `@target` on arbitrary sub-expressions or individual struct fields
   would make record layouts and expression types shift invisibly mid-expression. Placing conditions on
   declarations, block statements, enum variants, and match arms keeps conditional control flow and ABI
   boundaries explicit.

## Choosing a definition

```agni run expect-exit=0
module targets::select;

@target::os("windows")
fn platform(): i32 {
    return 1;
}

@target::os("linux")
fn platform(): i32 {
    return 2;
}

@target::os("macos")
fn platform(): i32 {
    return 3;
}

@target::family("posix")
@target::arch("aarch64")
fn arm_posix(): bool {
    return true;
}

fn main(): i32 {
    if (platform() > 0) {
        return 0;
    }
    return 1;
}
```

- The primary target predicates are `os`, `arch`, and `family`, each taking one string literal:
  - `os`: `"windows"`, `"linux"`, `"macos"` (plus `"none"` and `"uefi"`, which parse cleanly and evaluate to `false` on current profiles).
  - `arch`: `"x86_64"`, `"aarch64"` (`"arm64"` is `E0121`, even though profile names say `arm64`; `"riscv64"` also parses and evaluates to `false` on current profiles).
  - `family`: `"windows"`, `"posix"` (Linux + macOS), `"freestanding"`. `posix` is a family, not a promise of identical APIs:
    Linux-only code should test `os("linux")`.
- Additional target predicates: `abi` (`"msvc"`, `"sysv"`, `"aapcs64"`, `"darwin"`, `"efiapi"`), `env` (`"msvc"`, `"gnu"`, `"darwin"`, `"none"`), `endian` (`"little"`, `"big"`), `pointer_width` (`"16"`, `"32"`, `"64"`), and `feature` (static target CPU features such as `@target::feature("avx2")` or `@target::feature("neon")`, reflecting `--cpu` / `--target-feature` flags).
- Stacked conditions are AND: `arm_posix` exists only on Linux or macOS on ARM64.
- Conditions attach to the `module` declaration itself (gating the entire file), functions, methods, structs, enums, constants, `static`s, `type` aliases, interfaces, `impl` conformances, `static_assert`s, imports, block statements, enum variants, and match arms (next section). Struct fields and expressions cannot carry them.
- A target where no alternative is active has no definition at all: calling `platform()` there is an unknown
  name (`E0100`), so cover every target you build for.

## Combining conditions, blocks, variants and arms

`any`, `all` and `not` combine predicates; `abi`, `env`, `endian` and `pointer_width` test the rest of the
target model. A condition on a block statement keeps or drops that block; on an enum variant it keeps or drops
the variant, and a `match` arm naming a gated variant repeats the variant's condition:

```agni run expect-exit=0
module targets::blocks;

enum Backend {
    @target::os("windows") d3d12 { adapter: i32 },
    @target::not(os("windows")) vulkan { version: i32 },
    headless,
}

fn pick(): Backend {
    @target::os("windows") {
        return .d3d12 { adapter: 0 };
    }
    @target::all(family("posix"), pointer_width("64")) {
        return .vulkan { version: 13 };
    }
    return .headless;
}

fn main(): i32 {
    return match pick() {
        @target::os("windows") .d3d12 { adapter } => adapter,
        @target::not(os("windows")) .vulkan { version } => version - 13,
        .headless => 0,
    };
}
```

- The `match` has no catch-all and is exhaustive on every target: inactive variants are gone before the
  check. Implicit discriminants still count inactive variants, so a `c enum` keeps one C ABI everywhere.
- An arm whose condition does not repeat its variant's condition is `E0122`; using an inactive variant is an
  unknown name with a note naming the condition it needs.

## Conditional imports

An import behind an inactive condition is never opened, so a module that exists only on one platform can be
imported conditionally:

```agni run expect-exit=0
module targets::imports;

@target::os("macos")
import platform::darwin as backend;

fn main(): i32 {
    return 0;
}
```

There is no `platform/darwin.agni` beside this file. Checking it with `--target macos-arm64` would report the
missing module (`E0110`); every other target never looks.

## Errors

Two definitions active for the same target is `E0123`. Conditions have no precedence, so an unconditional
definition next to a conditional one overlaps on every target the condition matches:

```agni expect-error=E0123
module targets::overlap;

fn platform(): i32 {
    return 0;
}

@target::os("windows")
fn platform(): i32 {
    return 1;
}

@target::os("linux")
fn platform(): i32 {
    return 2;
}

fn main(): i32 {
    return platform();
}
```

An unknown predicate is `E0120`, an unknown value `E0121`:

```agni expect-error=E0120
module targets::unknown_predicate;

@target::cpu("x86_64")
fn fast(): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

```agni expect-error=E0121
module targets::unknown_value;

@target::os("win64")
fn fast(): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

`E0122` is a condition in a place that cannot carry one, or with an argument that is not a string literal.
`E0804` is a `@build::feature("name")` whose name the package's `[features]` table does not declare, or a
`pub` item that only exists when a feature is off (`not(feature)`).

## Package features and profiles

A package declares features in `agni.toml`; `@build::feature("name")` tests them in that package's
code only. A dependency gets the union of what every dependent asks for: its own `default` (unless
that dependent sets `default_features = false`), the dependent's `features = [..]`, and any
`"dep/feature"` entry of an enabled feature.

```toml
[dependencies]
gfx = { path = "../gfx", features = ["vulkan"], default_features = false }

[features]
default = ["fast"]
fast = ["gfx/simd"]
debug_draw = []

[profile.bench]
inherits = "release"
```

- `agni build --features debug_draw`, `--no-default-features`, `--all-features` choose the root's
  features; `--profile bench` builds into `.agni/build/bench` and `@build::profile("release")` is
  true there too.
- `agni.lock` (format 2) records each package's default feature set; CLI choices never rewrite it,
  and `--locked` fails when a manifest change would. A format-1 lock is refused: delete it and run
  `agni fetch`.
- Toggling a feature rebuilds only the modules whose conditions read it (and their importers when
  an interface changes).

## Test builds (`@build::test`)

`@build::test` takes no arguments. It is active in the language server, in projects using
`agni test` or `agni check --test`, and in standalone files using `agni build main.agni --test`
or `agni check main.agni --test`. Combine it with `@target::not(build::test)`,
`@target::any(...)` or `@target::all(...)`.

- Pair `@build::test import ...;` with `@build::test test "..." { ... }` or `@build::test` helper declarations
  (`fn`, `struct`, `enum`, `const`, `impl`) and `@build::test { ... }` blocks so test-only imports and helpers are
  excluded from normal `build` and `check`.
- Unannotated `test "..."` blocks continue to be type-checked in every build.

## `--target` and `capabilities`

```text
agni check main.agni --target macos-arm64
agni check main.agni --target linux-arm64 --format json
agni build main.agni --target linux-arm64 --emit-obj -o out
agni build main.agni --target linux-arm64 --emit-obj --release -o out-rel
llvm-readelf -h out/cgu-0.o
llvm-nm --undefined-only out/cgu-0.o
agni check --target linux-x64 --offline --locked
agni capabilities --format json
```

- Profiles: `windows-x64` (MSVC), `windows-x64-gnu` (experimental UCRT portable), `windows-arm64`,
  `linux-x64`, `linux-arm64`, `macos-x64`, `macos-arm64`.
- On Windows, `windows-x64` remains the MSVC default (`x86_64-pc-windows-msvc`). `windows-x64-gnu`
  (`x86_64-w64-windows-gnu`, UCRT) is a separate experimental portable target; Agni never silently
  substitutes one for the other or reinterprets existing MSVC projects/libraries.
- `--target` selects declarations and checks the program as that target would see it. Pure `check` requires no
  SDK, LLVM target machine, linker, or runner. Every profile emits objects with `--emit-obj`:
  `agni build app.agni --target linux-arm64 --emit-obj -o out` writes `out/cgu-0.o` .. (ELF / COFF / Mach-O for
  that target, runtime symbols such as `agni_panic` left undefined at `-O0`, no link, no runtime or runner needed).
  Without a matching target SDK, linking a foreign target fails (`E0901` on baseline builds; `sdk_missing` with
  the target doctor/SDK resolver). Passing `--cpu=native` on a foreign target is rejected with `cpu_native_cross`.
- Foreign target builds default to `.agni/build/<target>/<profile>/` while native host defaults remain unchanged.
  An explicit `-o PATH` overrides the default. Linux ELF executables produced on Windows never get a `.exe` suffix
  (`smoke`, `libapi.so`, `libapi.a`).
- `agni capabilities --format json` prints JSON: the host, supported features, and one entry per profile with its OS,
  architecture, ABI, pointer width, families and `code_generation` (`host_only` for the host, `codegen_only`
  for profiles without a configured link provider). The report uses capability schema 2.0.
  See `docs/architecture/feature-inventory.md` for the record
  fields and the meaning of each status.
  Look up an ID in `features` and check its status, targets and requirements.
  An ID alone does not imply support. For example, `generators` is experimental.
- `agni fmt` keeps every alternative as written; it never selects for the host.

The profile list above excludes 32-bit, musl and freestanding targets.
The compiler tests `test_cross_object_emission`, `test_cross_emit_obj_mode_restrictions`,
`test_cross_link_without_sdk_characterization`, `test_native_host_link_unaffected_by_cross_check`
and `test_embedded_runtime` check object generation and target restrictions in `tests/test_compiler.py`.

## Target SDKs and cross-linking

For `linux-arm64` (`aarch64-unknown-linux-gnu`), cross-linking uses host Clang and `ld.lld` in GNU ELF
flavor with a relocatable, symlink-free target SDK described by `target-sdk.json` (schema `1`) and
a SHA-256 inventory in `files.json`.

### Support matrix

| Profile / Triple | ABI / Libc / CPU baseline | Loader / Kernel interface | Cross-link & execution |
| --- | --- | --- | --- |
| `linux-arm64` / `aarch64-unknown-linux-gnu` | ELF64 LSB, LP64, AAPCS64, glibc (Ubuntu 24.04 ARM64 baseline), CPU `generic` (FP+NEON, no unintended LSE/SVE) | `/lib/ld-linux-aarch64.so.1`, asm-generic Linux syscalls | Native link on Linux ARM64; cross-link from Windows x64 and Linux x64 with target SDK; run natively or via explicit `--runner qemu-user` on Linux |
| `linux-x64` / `x86_64-unknown-linux-gnu` | ELF64 LSB, LP64, System V, glibc | `/lib64/ld-linux-x86-64.so.2` | Native on Linux x64; `check` and `--emit-obj` elsewhere |
| `windows-x64` / `x86_64-pc-windows-msvc` | COFF, LLP64, MSVC | Windows SDK / MSVC CRT | Native default on Windows x64 (legacy/system mode); `check` and `--emit-obj` elsewhere; never silently replaced by UCRT |
| `windows-x64-gnu` / `x86_64-w64-windows-gnu` | COFF, LLP64, MinGW-w64 / UCRT | Windows UCRT (no VC redistributable) | Default profile of portable Windows archive (`agni-<ver>-portable-windows-x64-ucrt.zip`); runs natively on Windows x64; legacy MSVC (`windows-x64`) preserved via `--target windows-x64` / `AGNI_TOOLCHAIN_MODE=system` |
| `windows-arm64`, `macos-x64`, `macos-arm64` | Existing profiles | Existing definitions | `check` and `--emit-obj` |

### SDK selection precedence

1. `--target-sdk PATH` (CLI flag; never falls back to host native)
2. `AGNI_TARGET_SDK` environment variable (never implicitly switches the target profile)
3. Conventional location: `<prefix>/share/agni/targets/<profile>/`

### `agni target doctor`

Inspect target readiness before building or packaging:

```text
agni target doctor --target linux-arm64 --target-sdk "$SDK" --verify --format json
```

Schema `1` JSON output always prints a single document on stdout (even on failure) with:
`schema`, `host`, `target`, `triple`, `provider`, `check`, `objects`,
`link: { executable, static, shared }`, `execution: { direct, runner }`, and
`reasons: [{ operation, reason }]`. `--verify` validates `files.json` SHA-256 digests and
runs a link probe in a private temporary directory without modifying user directories.

Stable reason codes: `target_unknown`, `cpu_native_cross`, `sdk_missing`, `sdk_target_mismatch`,
`tool_missing`, `runtime_variant_missing`, `wrong_machine`, `sysroot_incomplete`,
`unsupported_mode`, `runner_missing`, `sdk_changed`, `output_conflict`.

### Windows PowerShell cross-build (no WSL required)

```powershell
$Sdk = "C:\Agni SDKs\linux-arm64"
agni target doctor --target linux-arm64 --target-sdk "$Sdk" --verify --format json
agni build smoke.agni --release --target linux-arm64 --target-sdk "$Sdk" -o ".\out\smoke"
llvm-readelf -h -l -d ".\out\smoke"
agni test --no-run --target linux-arm64 --target-sdk "$Sdk" --format json
```

Notice the output path `.\out\smoke` has no `.exe` suffix because it is a Linux ELF64 `EM_AARCH64`
executable. Transfer the executable (or the `--no-run` test manifest bundle) to a native Linux
ARM64 host to execute tests without rebuilding.

### Linux x64 cross-build and explicit QEMU runner

```sh
SDK="/opt/agni-sdks/linux-arm64"
agni target doctor --target linux-arm64 --target-sdk "$SDK" --verify --format json
agni build smoke.agni --release --target linux-arm64 --target-sdk "$SDK" -o ./out/smoke
agni run smoke.agni --release --target linux-arm64 --target-sdk "$SDK" --runner qemu-user
```

`--runner qemu-user` invokes fixed argv `qemu-aarch64 -L <loader-root> <exe> [args...]` with no
shell evaluation. It is available on Linux hosts only and is never selected automatically.

### Native Linux ARM64 bring-up

```sh
test "$(uname -m)" = aarch64
bash scripts/build-linux.sh Release --skip-tests
cmake --install build --prefix "$PWD/dist/linux-arm64"
"$PWD/dist/linux-arm64/bin/agni" capabilities --format json
"$PWD/dist/linux-arm64/bin/agni" build smoke.agni --release -o ./out/smoke
llvm-readelf -h -l -d ./out/smoke
./out/smoke; echo "exit=$?"
```

### Managing local target SDKs offline

Use the offline target lifecycle commands (no network access by default):

```text
agni target list
agni target add linux-arm64 --from ./agni-0.20.0-portable-sdk-linux-arm64-r1.tar.gz
agni target remove linux-arm64
agni doctor --verify
```

Bundled SDKs under `<root>/share/agni/targets/<profile>/` are immutable and never removed by
`agni target remove`. User-added optional SDKs live under `<AGNI_HOME>/sdks/<profile>/<content-id>/`
with atomic activation and reader leases so active builds keep their selected generation.

### Offline SDK installation and rollback

Target SDK archives are versioned independently from host compiler archives (portable SDKs use
`agni-<version>-portable-sdk-<profile>-r<runtimeAbi>.tar.gz`) and contain no symlinks, so they
unpack cleanly offline on Windows (even in paths with spaces or Unicode without Developer Mode)
and Linux:

1. Verify the release archive checksum against `SHA256SUMS.txt`.
2. Extract each SDK generation into its own immutable directory (for example
   `linux-arm64-gen1` and `linux-arm64-gen2`), or import it with `agni target add`.
3. Validate the extracted directory offline with
   `agni target doctor --target linux-arm64 --target-sdk <dir> --verify --format json`.
4. To roll back after an incompatible update, point `--target-sdk` (or `AGNI_TARGET_SDK`) back to
   the prior known-good SDK generation paired with its matching Agni release archive. Incompatible
   cache or daemon record schemas miss cleanly and rebuild without reusing cross-target state.

## Coming from C, C++, and Rust

| Concept | C / C++ | Rust | Agni |
|---|---|---|---|
| Conditional function / item | `#ifdef _WIN32 ... #endif` | `#[cfg(target_os = "windows")]` | `@target::os("windows")` |
| Boolean combinators | `&&`, `\|\|`, `!`, `defined(...)` | `all(...)`, `any(...)`, `not(...)` | `@target::all(...)`, `@target::any(...)`, `@target::not(...)` |
| Stacked attributes | Nested `#if` | Multiple `#[cfg]` (AND) | Multiple `@target::...` (AND) |
| Inactive branch syntax check | **Skipped** by preprocessor | Parsed (must be valid tokens/AST) | **Parsed** (must be valid Agni AST) |
| Conditional block / arm | `#ifdef` around statements / cases | `#[cfg]` on stmts / match arms | `@target::... { ... }`; gated arm repeats variant condition |
| Conditional struct field | `#ifdef` inside `struct` | `#[cfg]` on struct fields | Disallowed (`E0122`); gate the whole `struct` or use a gated `enum` variant |
| Feature flags | `-DFOO` macros | `#[cfg(feature = "foo")]` | `@build::feature("foo")` (no removing `pub` items via `not`) |
| Test-only code | `-DTESTING` | `#[cfg(test)]` | `@build::test` |
| Static CPU feature selection | `#ifdef __AVX2__` | `#[cfg(target_feature = "avx2")]` | `@target::feature("avx2")` (compile-time target config) |

Unlike C++ `if constexpr`, which runs during template instantiation and skips semantic checks only in the untaken branch *after* parsing and name lookup of non-dependent names, Agni's `@target` pass executes **before** name lookup. Inside an inactive `@target::os("linux") { ... }` block, you can call Linux-only functions that do not exist on Windows—just make sure the block is syntactically valid Agni.

Unlike Rust `#[cfg]` on struct fields, Agni rejects `@target` on struct and union fields (`E0122`). When a struct needs platform-specific fields, either gate two separate `struct` definitions or store a target-specific `enum` / wrapper type inside an unconditional field.

## Counter-Intuitive Behavior & Watch-Outs

1. **Host builds can hide `E0123` overlaps on other targets.**
   Duplicate-definition checking runs *after* inactive items are stripped. If you write an unconditional `fn api(): i32` alongside `@target::os("linux") fn api(): i32`, checking on `windows-x64` strips the Linux definition and passes cleanly—then fails with `E0123` on `linux-x64`. Always check all target profiles in CI.
2. **Match arm conditions are compared by normalized syntax, not semantic equivalence.**
   When an `enum` variant carries a condition such as `@target::not(os("windows"))`, the `match` arm handling that variant must repeat the exact normalized condition stack (`@target::not(os("windows"))`). Writing `@target::family("posix")` on the arm fails with `E0122`, even though both match Linux and macOS! (Order among stacked `@target::...` attributes does not matter because the compiler sorts and deduplicates them.) Conversely, an **ungated** variant allows `@target::...` on a match arm—which drops that arm on non-matching targets, so keep a fallback arm on other targets and avoid duplicating the arm on the matching target (`E0311`).
3. **`@build::feature` rules are checked even inside inactive `@target` blocks.**
   The compiler checks every `@build::feature("name")` across the entire file regardless of whether its enclosing `@target::os(...)` is active. An undeclared feature name or a `pub` declaration (or `pub enum` variant) gated behind `not(feature("..."))` produces `E0804` on every target, not just the target where the declaration is active.
4. **Inactive `enum` variants keep their discriminant slot.**
   When an enum variant is inactive for a target, the compiler clears its payload fields and refuses references to it (`E0100`), but **keeps its slot in the discriminant sequence**. This guarantees that a `c enum` or serialized `enum` never silently renumbers variants between Windows and Linux.
5. **Gating an entire module (`@target::... module foo;`).**
   Placing `@target::os("windows")` directly on the `module ...;` header causes non-Windows builds to load the module as completely empty—no declarations, no `import`s opened, and no `@build::embed` files read.
6. **`@target::feature("...")` vs runtime CPU dispatch.**
   `@target::feature("avx2")` tests the *compile-time* target CPU/feature flags (and implies dependencies such as `"avx"` and `"sse4.2"`). For runtime feature detection on a baseline binary, use `std::cpu::has_feature` with `@codegen::target_feature` instead ([chapter 24](24-simd.md#cpu-features-and-dispatch)).

```agni run expect-exit=0
module targets::watchouts;

@target::feature("avx2")
fn simd_mode(): i32 {
    return 2;
}

@target::not(feature("avx2"))
fn simd_mode(): i32 {
    return 1;
}

@target::os("windows")
enum HandleKind {
    win32,
    generic,
}

@target::not(os("windows"))
enum HandleKind {
    posix,
    generic,
}

fn main(): i32 {
    let mode = simd_mode();
    let k = HandleKind::generic;
    return match k {
        .generic => if (mode >= 1) { 0 } else { 1 },
        _ => 2,
    };
}
```

For user-defined annotations and `const for` reflection, see [chapter 27](27-annotations.md).
