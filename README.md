<p align="center">
  <img src="docs/assets/clynx-logo.png" alt="Clynx logo" width="128">
</p>

# Clynx

**Clynx** is a systems programming language and native LLVM/Clang 23 toolchain licensed under the [MIT License](LICENSE). It ships two native executables:

- **clynxc** — compiles Clynx sources and verifies types, ownership, borrowing, and explicit error-handling obligations.
- **clynx** — manages packages, lockfiles, git/registry dependencies (`https://pkg.willram.dev`), formatting, LSP, and native builds.

The [language specification](docs/Crux_Language_Spec.md) is the normative authority. For day-to-day learning and API lookup, see the [Programmer's Manual](docs/manual/README.md), [Agent Guide](docs/agents/crux-for-agents.md), [Standard Library Index](docs/std-index.md), [decision index](docs/ledger.md), and [historical designs](docs/history.md).

`clynx fmt FILE...` formats source files (`--check`, `--stdin`, `clynx.toml`), and `clynx lsp` serves compiler-backed diagnostics, symbols, hover, go-to-definition, code actions, and formatting over stdio.

## Language highlights

- **Default-private modules**: Declarations and fields are private unless marked `pub`. Module paths use `::`; fields, methods, and associated constructors use `.`.
- **Explicit imports**: `import library::Value;` and `import library::read as read_value;` resolve module members cleanly with [executable import fixtures](examples/imports/README.md).
- **Ownership, borrowing & `ref struct`**: Explicit `from` lifetimes, [`ref struct`](docs/manual/06-borrowing.md) borrowed fields, borrowed enum matching ([example](examples/borrowed-enums.cx)), and explicit `Result` propagation including borrowed errors ([direct](examples/returned-borrows.cx), [fallible](examples/borrowed-results.cx), [manual](docs/manual/09-errors.md#borrowing-a-result)).
- **Target conditions**: `@target::os`, `@target::arch`, `@target::family`, `@target::feature`, `@build::profile`, and `@build::feature` ([Targets](docs/manual/12-targets.md)).

## Feature support

Run `clynxc capabilities --format json` or `clynx capabilities --format json` to inspect the [capability report](docs/architecture/feature-inventory.md) for IDs in [features.toml](features.toml) and the [implementation status appendix](docs/Crux_Language_Spec.md#implementation-status).

<!-- BEGIN generated feature inventory -->
| Scope | Stable | Limited | Experimental | Unsupported | Planned | Removed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Language | 100 | 22 | 1 | 1 | 0 | 0 |
| Standard library | 7 | 0 | 0 | 0 | 0 | 0 |
| Compiler | 10 | 1 | 0 | 0 | 0 | 0 |
| Project tool | 4 | 0 | 0 | 0 | 0 | 0 |
<!-- END generated feature inventory -->

## Build the toolchain

Windows x64 prerequisites: LLVM **23.1.1**, CMake 3.25+, Ninja, Python **3.11+**, Visual Studio C++ x64 Build Tools, and a Windows SDK.

~~~powershell
./scripts/build.ps1
./scripts/build.ps1 -Configuration Release
~~~

Ubuntu Linux x64 prerequisites: Clang **23.1.6** (`clang-23`, `clang++-23`), CMake 3.25+, Ninja, Python **3.11+**, native GCC/libc headers, and linker.

~~~bash
bash scripts/build-linux.sh
bash scripts/build-linux.sh Release
~~~

Linux test builds [stage std libraries](docs/architecture/linux-vendor-stage.md) alongside `clynxc` (see also [Linux CI checks](docs/architecture/linux-ci.md)). Use `CRUX_CLANG`, `CRUX_LLVM_VERSION`, and `CRUX_CXX` to select an explicit Clang installation. <!-- rename-crux:keep -->

`clynxc check --target` checks cross-target [target profiles](docs/manual/12-targets.md); `clynxc build --target` emits objects with `--emit-obj`.

## Compile & run directly

~~~powershell
./build-release/clynxc.exe check examples/aggregate-results.cx --format json
./build-release/clynxc.exe build examples/arithmetic.cx -o build-release/arithmetic.exe
./build-release/arithmetic.exe
./build-release/clynxc.exe run examples/modules/main.cx
./build-release/clynxc.exe capabilities --format json
~~~

## Packages & sparse registry

With `clynx` on `PATH`:

~~~text
clynx new my-app
cd my-app
clynx add json_utils@^1.0          # resolve from https://pkg.willram.dev (or --path / --git)
clynx check --offline --locked
clynx build --offline --locked
clynx test --offline --locked
clynx run --offline --locked
~~~

`clynx.toml` supports local path dependencies, pinned Git dependencies (`clynx add ALIAS --git URL --rev HASH`), and versioned packages from `https://pkg.willram.dev` (`clynx login`, `clynx publish`, `clynx yank`, `clynx owner`; see [package registry architecture](docs/architecture/package-registry.md)). `clynx.lock` pins exact versions, SHA-256 archive digests, and unpacked BLAKE3 tree checksums.

## C interop (`import c` & `@import_c`)

For calling C libraries directly from Clynx, configure `[c-interop]` in `clynx.toml` (`include_dirs`, `defines`, `libs`, `library_dirs`, `pkg_config`) and import headers directly in source:

~~~clynx
import c "sqlite3.h" as sql;
const zlib = @import_c("zlib.h");
~~~

Generated bindings are cached deterministically under `.clynx/cimport/` via `libclang`, and C calls stay bounded inside `unsafe { ... }`. Lower-level escape hatches (`extern C fn`, `clynx bind-c`, `[c-source.*]`) remain available; see [Manual Chapter 17](docs/manual/17-c-interop.md) and [c-import architecture](docs/architecture/c-import.md).

## Quality, sanitizers & migration

- **C++ formatting & tidy**: `./scripts/check-cpp.ps1 -FixFormat`, `cmake --build build --target quality`, `git config --local core.hooksPath .githooks`. On Ubuntu, `bash scripts/setup-linux-quality.sh` and `python3 scripts/check_cpp.py --build-dir build-linux`.
- **Sanitizers & fuzzing (Linux Clang)**: `bash scripts/build-linux.sh --sanitize` (`build-linux-asan`), `bash scripts/build-linux.sh --fuzz` (`build-linux-fuzz/crux-fuzz-{lexer,parser,checker,borrow,formatter}`).
- **Toolchain migration**: see the [language migration guide](docs/migration/language.md).

## License

Licensed under the [MIT License](LICENSE).
