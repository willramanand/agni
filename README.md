<p align="center">
  <img src="docs/assets/agni-logo.png" alt="Agni logo" width="128">
</p>

# Agni

**Agni** is a systems programming language built on LLVM/Clang 23 and distributed under the [MIT License](LICENSE).
The `agni` executable checks types, ownership, borrowing and error handling. It also builds native programs,
manages packages, formats source and runs the language server.
Explore the [Agni programming language](https://agnilang.org/), take the [tour](https://agnilang.org/tour) or [install the toolchain](https://agnilang.org/install).

The [language specification](docs/Agni_Language_Spec.md) is the normative authority. New to Agni? Start with the [Language Tour](docs/tour/README.md) or browse the [concise feature examples](examples/README.md). For deep technical reference and API lookup, see the [Technical Manual](docs/manual/README.md), [Agent Guide](docs/agents/agni-for-agents.md), [Standard Library Index](docs/std-index.md), [decision index](docs/ledger.md), and [historical designs](docs/history.md).

## Get started

[Install Agni](https://agnilang.org/install) or [build it from source](#build-the-toolchain).
With the installation's `bin` directory on `PATH`, open a new terminal and create a project.

~~~text
agni --version
agni new hello
cd hello
agni check
agni run
~~~

Run `agni` or `agni ui` in the project to open the [terminal menu](docs/manual/02-toolchain.md#terminal-menu).
Use the arrow keys or mouse wheel to select an action, then press Enter or click **Launch**.
Press **?** for the selected action's guide or **Esc** to return. Use `agni --help` for plain command help.

Have a single source file? Run `agni check hello.agni` or `agni run hello.agni`.
For zero-prerequisite installs, extract a [portable self-contained archive](docs/manual/02-toolchain.md#portable-self-contained-archive-no-install-required); for legacy/system installs, install the [host LLVM and SDK prerequisites](docs/manual/02-toolchain.md#native-build-requirements-legacy--system-mode).
Omit the file to use the current package. See `agni help files` and `agni help projects` for the options.

Use [`agni fmt --check`](docs/manual/02-toolchain.md#agni-fmt) to check formatting without writing files.
`agni lsp` serves diagnostics, symbols, hover, navigation, code actions and formatting over standard I/O.

## Language highlights

- **Default-private modules**: Declarations and fields are private unless marked `pub`. Module paths and type-level members (`Type::new()`, `Enum::variant`, `T::Item`) use `::`; fields and instance methods use `.`.
- **Explicit imports**: `import library::Value;` and `import library::read as read_value;` resolve module members cleanly with [executable import fixtures](examples/imports/README.md).
- **Ownership, borrowing & `ref struct`**: Explicit `from` lifetimes, [`ref struct`](docs/manual/06-borrowing.md) borrowed fields ([example](examples/memory/ref_struct.agni)), enum matching ([example](examples/data/enums_match.agni)), and explicit `Result` propagation including borrowed returns ([borrowing](examples/memory/borrowing_from.agni), [errors](examples/errors/fails_try.agni), [manual](docs/manual/09-errors.md#borrowing-a-result)).
- **Target conditions**: `@target::os`, `@target::arch`, `@target::family`, `@target::feature`, `@build::profile`, and `@build::feature` ([Targets](docs/manual/12-targets.md)).

## Feature support

Run `agni capabilities --format json` to inspect the [capability report](docs/architecture/feature-inventory.md) for IDs in [features.toml](features.toml) and the [implementation status appendix](docs/Agni_Language_Spec.md#implementation-status).

<!-- BEGIN generated feature inventory -->
| Scope | Stable | Limited | Experimental | Unsupported | Planned | Removed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Language | 100 | 22 | 0 | 1 | 0 | 1 |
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

Linux test builds [stage native libraries](docs/architecture/linux-vendor-stage.md) for the standard library.
See the [Linux CI checks](docs/architecture/linux-ci.md) for the corresponding build stages.
For a custom CMake configuration, select a matching toolchain with `CMAKE_CXX_COMPILER`, `AGNI_CLANG` and `AGNI_LLVM_VERSION`.

After a release build, run `./build-release/agni.exe --version` on Windows or
`./build-linux-release/agni --version` on Linux. For an installation, keep the executable
with its matching [libraries and share directory](docs/manual/02-toolchain.md#installation).

## Compile & run directly

From the repository root, run the following commands in PowerShell.

~~~powershell
./build-release/agni.exe check examples/aggregate-results.agni --format json
./build-release/agni.exe build examples/arithmetic.agni -o build-release/arithmetic.exe
./build-release/arithmetic.exe
./build-release/agni.exe run examples/modules/main.agni
./build-release/agni.exe capabilities --format json
~~~

The arithmetic example returns 30 as its exit status. Use `--target` with `check` to verify a
[target profile](docs/manual/12-targets.md) and `build --emit-obj` to emit objects for that profile.

## Packages & sparse registry

From the `hello` directory created above, run these commands to prepare the locked dependencies
and check a reproducible build. For a project with external dependencies, the fetch step may need network access.

~~~text
agni fetch --locked
agni check --offline --locked
agni build --offline --locked
agni test --offline --locked
~~~

`agni.toml` supports local path dependencies, pinned Git dependencies (`agni add ALIAS --git URL --rev HASH`), and versioned packages from `https://pkg.agnilang.org` (`agni login`, `agni publish`, `agni yank`, `agni owner`; see [package registry architecture](docs/architecture/package-registry.md)). `agni.lock` pins exact versions, SHA-256 archive digests, and unpacked BLAKE3 tree checksums.

## C interop (`import c` & `@import_c`)

For calling C libraries directly from Agni, configure `[c-interop]` in `agni.toml` (`include_dirs`, `defines`, `libs`, `library_dirs`, `pkg_config`) and import headers directly in source:

~~~agni
import c "sqlite3.h" as sql;
const zlib = @import_c("zlib.h");
~~~

Generated bindings are cached deterministically under `.agni/cimport/` via `libclang`, and C calls stay bounded inside `unsafe { ... }`. Lower-level escape hatches (`extern C fn`, `agni bind-c`, `[c-source.*]`) remain available; see [Manual Chapter 17](docs/manual/17-c-interop.md) and [c-import architecture](docs/architecture/c-import.md).

## Quality, sanitizers & migration

- **C++ formatting & tidy**: `./scripts/check-cpp.ps1 -FixFormat`, `cmake --build build --target quality`, `git config --local core.hooksPath .githooks`. On Ubuntu, `bash scripts/setup-linux-quality.sh` and `python3 scripts/check_cpp.py --build-dir build-linux`.
- **Sanitizers & fuzzing (Linux Clang)**: `bash scripts/build-linux.sh --sanitize` (`build-linux-asan`), `bash scripts/build-linux.sh --fuzz` (harnesses in `build-linux-fuzz/`).
- **Toolchain migration**: see the [language migration guide](docs/migration/language.md).

## License

Licensed under the [MIT License](LICENSE).
