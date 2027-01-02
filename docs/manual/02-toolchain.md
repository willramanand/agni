# The toolchain

The `agni` command checks and compiles programs, manages packages, runs tests, formats
source and starts the language server. Run `agni --help` anywhere for the command list.

## Installation

Agni ships one command for Windows x64, Linux x64 and Linux ARM64. Choose the archive for your host from the
[Agni releases](https://github.com/willramanand/agni/releases) or follow the
[installer instructions](https://agnilang.org/install). Check the available assets for
your release before choosing a platform. For a manual install, compare the archive's
SHA-256 digest with its entry in `SHA256SUMS.txt` and extract the complete archive
into a dedicated directory. Add its `bin` directory to `PATH`.

Keep `bin/agni` (`bin/agni.exe` on Windows) together with `share/agni/stdlib`,
`share/agni/debug`, `lib/agni/vendor` and `share/licenses/agni`. Moving just the
executable separates the compiler from the matching standard library and link inputs.

### Portable self-contained archive (no install required)

Portable archives bundle `bin/agni` (or `bin\agni.exe`), the private LLVM/Clang/LLD runtime under
`lib/agni/llvm/`, the matching native target SDK under `share/agni/targets/<profile>/`,
`toolchain.json`, `host-files.json`, the standard library, agent data, debuggers and license files.
No MSI, elevation, remote installer script or permanent `PATH` edit is required.

Asset names use a separate namespace from legacy archives:

- Linux x64: `agni-<version>-portable-linux-x64-gnu.tar.gz` (default profile `linux-x64`)
- Linux ARM64: `agni-<version>-portable-linux-arm64-gnu.tar.gz` (default profile `linux-arm64`)
- Windows x64 UCRT: `agni-<version>-portable-windows-x64-ucrt.zip` (default profile `windows-x64-gnu`; static CRT host binary, no Visual Studio or VC Redistributable required)
- Optional portable SDK: `agni-<version>-portable-sdk-<profile>-r<runtimeAbi>.tar.gz`

Portable archives omit flat `lib/agni/vendor/` and resolve all 11 vendored standard-library providers exclusively from `share/agni/targets/<profile>/vendor/`. External MSVC builds on Windows remain available via `--target windows-x64` with `AGNI_TOOLCHAIN_MODE=system`.

After verifying the archive checksum (and detached provenance when published), extract it into a
new directory of your choice and run from inside that folder:

```sh
AGNI="$(pwd)/bin/agni"
"$AGNI" --version
"$AGNI" doctor --verify
```

```powershell
$Agni = (Resolve-Path .\bin\agni.exe).Path
& $Agni --version
& $Agni doctor --verify
```

Then create and run a project in a separate writable directory using the full path to `agni`:

```sh
cd "$HOME/work"
"$AGNI" new hello
cd hello
"$AGNI" check
"$AGNI" build --release
"$AGNI" run
```

Manage local SDKs offline with `agni target list`, `agni target add <profile> --from <bundle>`,
and `agni target remove <profile>`. To remove a portable toolchain, wait for running `agni`
processes to exit and delete the extracted folder; your projects and caches stay intact.

To opt into externally installed system LLVM/SDK tools instead of bundled tools, set
`AGNI_TOOLCHAIN_MODE=system`.

### Native build requirements (legacy / system mode)

Install LLVM 23 on the host where you build programs. The Agni archive includes the
standard library and vendored libraries. The host supplies LLVM, Clang, the linker
and the system development files.

- On Windows x64, install LLVM in the default Program Files location and install
  Visual Studio C++ Build Tools with the Windows SDK. Agni uses LLVM's `lld-link`
  with the MSVC runtime and SDK libraries. A regular terminal works with a standard
  installation. For custom SDK layouts, open an x64 Developer Command Prompt.
- On Linux x64 or Linux ARM64, install LLVM 23, Clang 23, LLD 23 and the native GCC and libc
  development files. Install libclang 23 and its resource headers for C bindings.
  Agni checks the versioned LLVM installation under `/usr/lib/llvm-23` and the
  system locations for versioned tools and libraries.
- Target SDK archives for cross-linking (such as `linux-arm64` on Windows x64 or Linux x64)
  are distributed separately from the host compiler. Select one with `--target-sdk PATH`,
  `AGNI_TARGET_SDK`, or place it under `<prefix>/share/agni/targets/<profile>/`. See
  [Target SDKs and cross-linking](12-targets.md#target-sdks-and-cross-linking).

For nonstandard LLVM locations, set absolute file paths in the environment.

| Setting | File |
| --- | --- |
| `AGNI_LLVM_LIBRARY` | LLVM shared library for code generation |
| `AGNI_LIBCLANG` | libclang shared library for C bindings |
| `AGNI_CLANG` | Clang driver |
| `AGNI_LLD` | `lld-link.exe` on Windows or `ld.lld` on Linux |
| `AGNI_LLVM_AR` | `llvm-ar` on Linux |
| `AGNI_LLVM_SYMBOLIZER` | `llvm-symbolizer` for symbolized traces |
| `AGNI_TARGET_SDK` | Default directory for a target SDK when `--target-sdk` is omitted (never switches the target implicitly) |

Keep executable names intact when a tool is a symlink. For example, point
`AGNI_LLD` at `ld.lld` so LLVM selects the correct linker mode.

For development from a checkout, follow [Build the toolchain](https://github.com/willramanand/agni#build-the-toolchain).

Open a new terminal and create a small project in a directory you can write to.

```text
agni --version
agni new hello
cd hello
agni check
agni run
```

The generated `src/main.agni` returns zero without printing anything. Change the return
value and rerun `agni run` to see the program's status in your shell.

## Choose a command

Run `agni --version` to check the installed tool. For Agni 0.6.0 the output is
`agni 0.6.0`. The same executable runs the compiler, project commands, editor
server and terminal menu. See the [release notes](https://github.com/willramanand/agni/releases)
for the changes in each version.

`check`, `build`, `run` and `doc` accept a standalone file or a package.
A positional file selects the standalone form, even inside a package. Options can
precede it. For example, `agni check --format json hello.agni` checks a file.
An option's value, such as the path after `--manifest-path`, does not count as an entry file.

Without a file, `agni` searches for `agni.toml` in the current directory and its ancestors.
Use `agni check --manifest-path app/agni.toml` to choose another package. Package builds
read profiles, features and dependencies from the manifest and use `agni.lock` for the
resolved dependency graph. A standalone build starts from the entry file and its imports.
Use the package form when you need its dependencies or build settings.

| Question | Help command |
|---|---|
| How do I use a particular command? | `agni help build` or `agni build --help` |
| How do I build a file, library or object? | `agni help files` |
| How do I choose the package, build directory or features? | `agni help projects` |
| Which options control optimization and debug information? | `agni help codegen` |
| Why did a build reuse an object? | `agni help cache` |
| How do I control diagnostics, color or machine reports? | `agni help output` |
| What does a diagnostic mean? | `agni explain E0202` |

## Terminal menu

Run `agni` or `agni ui` in an interactive terminal. In a package the title shows
its name and the list offers **Check**, **Build**, **Test**, **Run**, **Lint**,
**Help** and **Version**. The footer previews the command. Outside a package or
at a virtual workspace root, only Help and Version are available. Open a package
directory or a workspace member for the other actions.

| Action | Keyboard | Mouse |
|---|---|---|
| Move up or down | Up or Down, `k` or `j`, Shift+Tab or Tab | Scroll the wheel |
| Select a row | Press its number | Click the row |
| View the selected action's guide | `?` or F1 | Click **Guide** |
| Return from the guide | Esc, `?` or F1 | Click **Back** |
| Run the previewed command | Enter | Click **Launch** |
| Close the menu | Esc in the list, or `q` from either view | Click **Close** in the list |

The `>` marks your selection. A `*` marks the row under the pointer. Moving the
pointer leaves your selection in place. You can keep the guide open and scroll
through the actions. The menu restores the terminal before launching the selected
command. Ctrl+C cancels the menu with exit status 130.

Enlarge the window if the menu asks for more space. Redirecting standard input
or standard output, or setting `TERM=dumb`, gives you help text instead of the
menu. Use explicit commands in scripts.

## Color and diagnostics

Run `agni check --diagnostic-style=rich --color=never` for source spans without
color. Use `agni help build --color=never` to save plain help. Color settings
are resolved in this order.

1. JSON output never includes ANSI styling.
2. Explicit `--color=always` or `--color=never` takes precedence on commands
   that accept color options.
3. `AGNI_COLOR=always` or `AGNI_COLOR=never` sets the default, including for
   the terminal menu. Set the environment variable before starting `agni ui`.
4. In automatic mode a nonempty `NO_COLOR` or `TERM=dumb` disables color.
   Otherwise the tool checks the relevant output stream for terminal support.

Use `--diagnostic-style=short` for locations, `plain` for notes or `rich` for source spans.
For automation, use `agni check --format json` or `agni build --format json` and
inspect the exit status. Package reports embed compiler details in `compiler_report_json`.

## Standalone files

| Command | What it does |
|---|---|
| `agni check FILE.agni` | parse, type-check and borrow-check; no code generated |
| `agni build FILE.agni [-o PATH] [--release]` | build an executable (host or SDK-backed target) |
| `agni run FILE.agni [--release] [--runner qemu-user]` | build, then run it (directly on host or via explicit `--runner qemu-user` on Linux); the exit code is the program's |
| `agni target doctor --target NAME [--target-sdk PATH] [--verify] [--format json]` | report target check, object, link and execution readiness |
| `agni capabilities [--format json]` | what this compiler supports (features, targets) |

`agni build FILE.agni --sanitize=address` enables AddressSanitizer on Windows and Linux. On
Windows its runtime DLL is copied beside the executable. `--sanitize=thread` (Linux only) builds with ThreadSanitizer
([chapter 23](23-threads.md#finding-data-races---sanitizethread)). A sanitizer this compiler or
target cannot build is `E0816`.
`--unsafe-checks=on|off` turns the raw pointer run-time checks (`P0008`, [chapter 14](14-unsafe-raw-memory.md#unsafe-checks))
on or off; they are on by default and off with `--release`. The setting is part of the build cache key.
`--deny-panic-from=SYM,..` (with an optional `--panic-allowlist=FILE`) on `check`, `build` and `run`
proves the named `export C fn`s reach no panic (`E0613`, [chapter 17](17-c-interop.md#proving-an-entry-never-panics---deny-panic-from)).

Save this example as `hello.agni`.

```agni run expect-exit=7
module toolchain::hello;

fn main(): i32 {
    return 7;
}
```

- `agni check hello.agni` prints nothing and exits 0 when the program is valid.
- `agni build hello.agni` writes `.agni/build/toolchain.hello.exe` under the current directory: the binary is
  named after the module, not the file (`-o PATH` picks the path). Debug builds are the default; `--release`
  turns on optimization. Arithmetic stays checked in both.
- `agni run hello.agni` builds and runs it; here the exit code is 7.

Useful options:

- `--format json` (check / build): diagnostics as one JSON document on stdout, for tools and editors. Each
  entry has `code`, `severity`, `message` and a `primary_span` (file, line, column, byte range).
- `--module-root DIR`: where imported modules are found (below).
- `--cache-root DIR`: where the build cache lives (default `.agni/compiler` under the current directory).
- `--target NAME` checks for another target. Use `--emit-obj` to generate
  objects for any [supported profile](12-targets.md) without an SDK, linker or runner.
  Linking a foreign target requires a matching target SDK via `--target-sdk PATH`,
  `AGNI_TARGET_SDK`, or `<prefix>/share/agni/targets/<profile>/` (only the host profile
  uses the embedded runtime; explicit `--target-sdk` never falls back to host native).
- `--target-sdk PATH`: explicit target SDK directory containing `target-sdk.json`
  (schema `1`) and `files.json`. Precedence is CLI `--target-sdk` > `AGNI_TARGET_SDK` >
  conventional `<prefix>/share/agni/targets/<profile>/`.
- `--runner qemu-user`: execute Linux ARM64 binaries explicitly under
  `qemu-aarch64 -L <loader-root> <exe> [args...]` on Linux hosts only (no shell evaluation,
  no silent fallback; refused on Windows).
- `--opt-level=0|1|2|3`: optimization level (default `0`; `--release` selects `2`; `1` is fast-dev, `3` is full `O3`).
- `--backend=auto|fast|llvm`: `O0` codegen backend (`auto` uses the fast x86-64 backend with LLVM fallback; overridable via `AGNI_BACKEND`).
- `--lint` / `--doc-check` / `--deny-warnings`: enable extra lint warnings (`W09xx`), `///` doc checks (`W0700`–`E0711`), or promote warnings to errors.
- `--verify-incremental` / `--explain-cache`: verify incremental builds against a clean shadow build in a temp directory, or print cache hit/miss reasons to stderr (`AGNI_VERIFY_INCREMENTAL=1`).
- `-j N`: codegen threads (default one per hardware thread).
- `--lto=off|full`: enable whole-program LLVM bitcode LTO on optimizing builds (`--opt-level >= 1`
  or `--release`); default `off`. (`--lto=thin` is accepted as a temporary alias with a warning
  until true ThinLTO ships; bitcode is emitted without a summary index.) In `agni.toml`, set
  `lto = "full"` (or alias `"thin"`) under `[profile.release]` or `[profile.dev]`; `[profile.release]`
  defaults to `lto = "off"` so cross-package AST inlining keeps rebuilds fast.
- `--progress=auto|always|never`: live stage progress on stderr (see Progress below).

### More than one file

`import a::b;` looks for `a/b.agni` below the module root. With `--module-root DIR` the root is explicit:

```agni file=geometry/area.agni
module geometry::area;

pub fn rectangle(width: i32, height: i32): i32 {
    return width * height;
}
```

```agni run expect-exit=24 file=main.agni
module toolchain::shapes;

import geometry::area;

fn main(): i32 {
    return area::rectangle(4, 6);
}
```

`agni run main.agni --module-root .` builds both. Only `pub` items are visible from other modules; chapter 10
covers imports, aliases and visibility.

## Projects

The `agni new hello` command from the installation example creates this layout.

```text
hello/
  agni.toml        package manifest
  agni.lock        resolved dependency graph (commit it)
  .gitignore       ignores /.agni/
  src/main.agni    entry file
```

`agni.toml` names the package and its entry file:

```text
[package]
entry = 'src/main.agni'
name = 'hello'
version = '0.1.0'
```

`agni new mylib --lib` makes a library instead (`src/lib.agni`, no `main`).

Inside the package directory:

| Command | What it does |
|---|---|
| `agni check` | check the package and its dependencies |
| `agni build [--release]` | build to `.agni/build/dev/` (or `.agni/build/release/`); a library (`src/lib.agni`) is checked, no executable |
| `agni run [--release] [-- ARGS...]` | build and run the entry program |
| `agni test [FILTER] [--fail-fast] [--release] [--no-run] [--runner qemu-user]` | run the package's `test` declarations, then every `tests/*.agni` program. Programs can import the package by name when it makes a valid alias. Use `import my_lib;` for `my-lib`. Reserved names such as `std` get no alias. Use `--fail-fast` to stop at the first failure. With `--no-run --format json`, build test binaries and emit a portable transport manifest (relative paths, SHA-256 digests, modes; no absolute host paths) |
| `agni add ALIAS --path DIR` | add a local path dependency, imported as `ALIAS` |
| `agni add ALIAS --git URL --rev HASH` | add a git dependency pinned to a full commit hash |
| `agni update [ALIAS]` | rewrite `agni.lock` from the manifests; `ALIAS` fetches that git dependency again |
| `agni fetch --locked` | prepare dependencies using the existing lockfile |
| `agni explain CODE` | print a full explanation and example for any diagnostic (`E0202`, `P0001`, ...) |
| `agni lint [--deny-warnings]` | run lint checks across the package |
| `agni fix [--dry-run]` | apply automatic fixes and migrations |
| `agni symbolize EXE [LOG]` | resolve panic stack addresses to `function` at `file:line` |
| `agni clean` | remove generated project outputs |
| `agni upgrade` | update an installed Agni toolchain |

In a project, `agni run --release -- --json "two words"` builds in release mode
and gives the program two arguments, `--json` and `two words`. Put Agni options
before `--`. The program starts in the directory where you invoked Agni, even
when `--manifest-path` points elsewhere.

Use `agni add NAME@VERSION` for a registry package. A local path or Git URL selects
a different source. Review changes to `agni.toml` and `agni.lock` together. After
`agni fetch --locked`, use `agni build --locked --offline` to require the existing
lock and use only local inputs and previously downloaded dependencies.

### Progress

On a terminal, `agni build`, `agni run` and `agni test` keep one stderr line updated with the stage,
its count and the unit being worked on:

```text
[ 37/412] checking std.hash
[ 12/140] testing app::parse_header  3 failed  4.1s
```

The stages are loading, checking, borrow-checking, codegen (cached code units counted apart) and linking;
`agni test` adds a testing stage and a summary line (passed / failed / skipped, wall time, the slowest
tests). The line is cleared before any diagnostic or test result is printed and at exit.

`--progress=auto` (the default) shows it only when stderr is a terminal, `TERM` is not `dumb`, `CI` is not
set and the output is not `--format json`; anywhere else nothing changes. `--progress=always` forces it:
off a terminal it prints one plain line per finished stage instead (`progress: check 412/412 31 ms`).
`--progress=never` turns it off. The `AGNI_PROGRESS` environment variable takes the same values when the
flag is not given.

### Tests

A `test` declaration is a module item with a string name and a body. It sits next to the code it tests
(it can call private functions) and is compiled only by `agni test`: `agni build` checks it but leaves it
out of the program, so tests cost nothing in a normal build.

```agni
module main;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

test "adds two numbers" {
    assert(add(1, 2) == 3);
    assert(add(-1, 1) == 0, "adding a negative");
}

test "overflow is caught" panics P0001 {
    let big: i32 = 2147483647;
    discard add(big, 1);
}

fn main(): i32 {
    return 0;
}
```

`assert(cond)` and `assert(cond, "message")` work in every build, inside tests and out. A false condition
stops the program with `P0009` at the `assert` call; the panic text holds the message, then the condition
as written:

```agni run expect-panic="assertion failed: sizes match (1 + 1 == 3)"
module main;

fn main(): i32 {
    assert(1 + 1 == 3, "sizes match");
    return 0;
}
```

A test passes when its body returns. `panics P0001` turns it around: the test passes only when the body
stops with that panic code, and fails if it returns or panics with another code. Test names are unique per
module (`E0880`).

`agni test` loads every module under `src/`, including modules that the entry
point does not import. It runs parallel tests before `@test::serial` tests and
then runs the integration programs. Use `--test-jobs N` to limit concurrency.

```text
test main::adds two numbers ... ok
test main::overflow is caught ... ok
test result: ok. 2 passed; 0 failed; 0 skipped; 0 filtered out
```

A panic stops the test program (there is no unwinding), so after a failed test `agni test` starts the
program again at the next test; one failure never hides the rest. `agni test NAME` runs only the tests
whose `module::name` contains `NAME`, and only the test programs whose file stem contains it (`smoke` for
`tests/smoke.agni`); `--exclude NAME` (repeatable) leaves out both by the same rule, and `--tag TAG` runs
only tagged tests, so no test program (programs have no tags). `--format json` adds `test_cases` (module, name, expected panic,
status, message, the test's own stdout / stderr) and `test_summary` to the JSON report. Any failure exits
1 (`PKG0010`).

A test that cannot run here (no GPU, no network) calls `std::test::skip("reason")`: the test ends at once and
is reported as `skipped: reason`, counted apart from passes and failures (`"status": "skipped"`, summary
`skipped`). A skip never fails the run. Outside `agni test` the call prints the reason line and exits 77.

### Test programs

A test program is a plain file in `tests/` with `fn main(): i32`; returning non-zero fails it. `agni test`
runs them after the `test` declarations, several at once, and shows each one's output in file order,
followed by a status line (`program tests/smoke.agni ... ok`, or `FAILED (exit 3)`). A failure (a unit test
or a program) never stops the run: every program runs, then `program result:` counts them and lists each
failed one with its exit code. The run exits 1 when a unit test failed, else with the first failed
program's exit code (`PKG0010`). `--fail-fast` stops at the first failure instead: after failed unit
tests no program runs, and no program after a failed one starts or is shown. A minimal `tests/smoke.agni`:

```agni run
module smoke;

fn main(): i32 {
    return 0;
}
```

### Optional Veyl UIX projects

An application can declare a Veyl UIX project in the root `agni.toml`. Ordinary Agni projects have no Veyl dependency. Point `AGNI_VEYL_SDK` at an absolute native SDK installation, or place `veyl-sdk` in the Agni installation root. The SDK version file records the package version (0.3.0 or newer), the UIX SDK 2 interface, the operating system and the exact producer compiler version. Use a matched SDK and native Windows or Linux target.

The registry [Veyl package](https://pkg.agnilang.org) supplies Agni source.
For UIX compilation, install the matching [native SDK](https://github.com/willramanand/agni-packages/blob/packages-v0.3.0/packages/veyl/docs/guides/standalone-sdk.md)
built with the same Agni version. For direct rendering, the [Rhift guides](https://github.com/willramanand/agni-packages/tree/packages-v0.3.0/packages/rhift/docs/guide)
cover the window, shader program, frame and presentation steps.

```toml
[veyl]
project = "ui/veyl.json"
module = "ui"
```

`project` is a project-relative JSON file. The optional module name defaults to `ui`. `agni check` compiles UIX and checks the generated interfaces. Import a component by name, for example `import ui::{App, Settings, load}`. `agni build` installs the runtime next to the executable. `agni run` performs the same build before starting the application. The developer chooses when to pump events or reload. These options introduce no UIX grammar into Agni source files.

Development uses an external bundle named after the executable with `.uib` appended. Release embeds the bundle. Set `assets = "external"` or `assets = "embed"` for an explicit policy. Use `try load(&app)` in either mode. In external mode call `try ui::reload(&app, &bundle)` between pumps to replace a compatible screen. The generated module, metadata and editor index live under `.agni/veyl`. Recheck after editing the UI to refresh cross-language navigation.

To export an Agni model, set `models = "models.toml"` under `[veyl]`. The following selector chooses checked public fields and an integer-backed enum. Resolve the model source relative to the selector. Its imports must be independent of the generated UI.

```toml
source = "src/app/types.agni"
module = "app.types"
generated = "ui"
enums = ["app::types::UserRole"]

[records]
"app::types::User" = ["id", "name", "email", "role"]
```

The independent producer command is `agni check src/app/types.agni --module-root src --veyl-export models.toml --veyl-out build/model`. It writes `types.uix`, `types.origin.json` and `veyl_models.agni`. Distribute the portable schema and component to other hosts. Keep native model definitions, private fields and the origin map with the producer.

## Project policy

Create `agni-lint.toml` next to `agni.toml`. Select the strict profile for project builds.

```toml
profile = "strict"
```

A strict **project** `agni build` checks the selected entry and its reachable first-party modules for lint errors and formatting differences before it returns a product, including a cached product. It does not rewrite source files. A formatting mismatch reports `F0002`. Run `agni fmt --check` to review differences, `agni fix --dry-run` to preview eligible edits, and `agni fmt` to apply formatting. Review changes before committing. A successful build covers its selected target and active code. It cannot certify an entire workspace.

Without this file, projects use the recommended profile. `agni build` then leaves lint and formatting to explicit commands. Plain `agni check`, `agni run` and standalone file builds keep their ordinary compiler behavior. A language error such as using a moved value fails under every profile. The policy file is independent of the lockfile and generated code.

Inspect effective settings before changing them.

```sh
agni lint --policy
agni lint --policy src/main.agni --json
agni lint --test --locked --offline
agni fmt --check
```

The first command shows the package's base settings. The second includes overrides matching the named file. The report identifies the formatter file, effective rule levels, their origins, locked rules and generated sources. With a virtual workspace, run the checks in **each** member. Check examples, additional targets and generated code explicitly in CI. The editor checks the open document. It does not certify a complete CI run.

### First-party checks

The standard library and first-party packages select `profile = "first-party"`. This profile inherits strict build behavior, including formatting checks, rule locks, path overrides and scoped exceptions. It also activates these checked-source rules. Recommended and strict leave them off unless a project enables them by name. None edits source automatically. A warning calls for review and an error fails the build.

| Rule | First-party level | Coverage |
| --- | --- | --- |
| W0960 `unnecessary_mutability` | warn | Used scalar locals with no assignment, address, receiver or borrow requiring caution. Inactive references prevent a suggestion. |
| W0961 `redundant_binding` | warn | A single inferred scalar alias or literal followed immediately by a return of that name. Keeps comments and explicit type boundaries. |
| W0962 `constant_boolean_condition` | error | An explicit true or false in an if statement. Loop sentinels are allowed. |
| W0963 `identical_branch_bodies` | error | A simple local predicate with matching single scalar or bare returns on both sides. Calls and commented branches are outside this check. |
| W0964 `shadowed_local` | warn | A scalar local hides a parameter with the same spelling and a different symbol. |
| W0965 `redundant_borrow` | warn | An immediate explicit shared borrow and dereference of a scalar local. |
| W0966 `ambiguous_boolean_parameters` | warn | A group of adjacent boolean parameters in a public function with a body, excluding tests, foreign ABI and required conformances. |
| W0967 `allocation_in_loop` | info | A shipped ArrayList capacity constructor in a loop with a potentially nonzero capacity. Separate owners may be necessary. |
| W0968 `unnecessary_clone` | warn | A shipped String clone queried directly for its length or emptiness. User methods are excluded. |
| W0969 `api_naming_type` | error | Public types, interfaces, aliases and annotations must use PascalCase (preserving standard acronyms and digit segments such as `Sha3_256`). Foreign `c struct` / `extern C` items are excluded. |
| W0970 `api_naming_value` | error | Public functions, methods, fields, parameters and native enum variants must use `lower_snake_case`. Foreign ABI items and `pub(pkg)` / private items are excluded. |
| W0971 `api_naming_const` | error | Public constants and statics must use `SCREAMING_SNAKE_CASE`. Foreign ABI items and `pub(pkg)` / private items are excluded. |
| W0972 `missing_public_doc` | error | Public declarations must carry a `///` documentation comment. |
| W0973 `public_internal_symbol` | error | Public declarations must not expose underscore-prefixed internal names; use `pub(pkg)` or private visibility. |
| W0974 `public_placeholder_parameter` | error | Public non-C-ABI parameters with opaque placeholder names such as `data2`, `idx2`, `arg0`, `tmp` or `foo`. Name parameters by meaning. |
| W0975 `unexplained_empty_error_arm` | error | An empty `err(_)` match arm requires an explanatory comment inside the arm or immediately above it. |
| W0976 `public_excessive_parameters` | warn | Public functions with more than six parameters should group related inputs into an options struct. Foreign ABI items are excluded. |
| W0977 `raw_integer_discriminant` | warn | Use a typed enum instead of a raw integer for a public discriminant parameter. Foreign ABI items are excluded. |

The offline repository audit compares declaration documentation, unsafe justifications and empty error handlers, including platform branches absent from the active build. It also reports naming, typed API and complexity candidates. An individual build cannot certify that review.

### Configurable lint rules

| Rule | Code | Recommended | Strict | Checked scope | Automatic fix |
| --- | --- | --- | --- | --- | --- |
| `redundant_conversion` | W0921 | warn | warn | Unnecessary cast in an argument or return | Drop the cast |
| `unused_private_declaration` | W0927 | warn | warn | Private function, constant or global with no external reference or documented intent | None |
| `unexplained_error_discard` | W0928 | warn | warn | Discarding a typed error payload without explaining why | None |
| `import.unused` | W0922 | warn | error | Unused explicit import bindings | Where a safe edit is available |
| `discard.needless` | W0938 | warn | error | Discards of expressions without a required result or resource obligation | Drop an unnecessary keyword |
| `move.redundant-return` | W0939 | warn | error | Return moves the checker already performs | Remove a redundant move |
| `recursion.direct` | W0940 | off | off | A resolved call to its own function or method, including calls with a base case | None |
| `unsafe.explicit-block` | W0941 | off | off | Explicit unsafe blocks in checked first-party code | None |

These are compiler-owned, local checks over checked syntax and resolved declarations. A direct self-call can be a correct algorithm. This check does not identify mutual recursion, indirect calls, stack bounds or nontermination. An unsafe-block restriction does not prohibit safe APIs that use unsafe code internally. Neither restriction is a runtime check. Other diagnostics keep their existing meaning. In particular, the W0922 standard library façade diagnostic remains distinct from an unused import.

Use `off` to disable a configurable check, `info` for guidance (reported as a JSON `note`), `warn` for a warning, `error` to fail unless a valid exception applies, and `forbid` to lock a rule against weakening or exceptions. `--deny-warnings` promotes warnings to a failing check and leaves informational findings alone. Use exact names. Unknown rules, levels, duplicate keys and invalid paths fail validation.

For example, a lead can set the following workspace policy for two members called `app` and `engine`.

```toml
profile = "strict"

[rules]
"unsafe.explicit-block" = "forbid"
"recursion.direct" = "warn"

[[overrides]]
files = ["engine/src/render/**"]
[overrides.rules]
"recursion.direct" = "error"
```

Both members inherit the unsafe-block restriction. A direct self-call warns in `app` and fails in `engine/src/render`. A member can set its own `[rules]` without redeclaring the workspace profile. Root rules apply first, followed by member rules and matching workspace then member overrides in declaration order. A locked rule cannot be weakened. Paths use forward slashes relative to the declaring configuration. Use exact `.agni` paths or a directory followed by `/**`. Arbitrary glob syntax, absolute paths and parent traversal are rejected.

For a generated binding, declare exact machine-produced paths with a top-level `generated = ["src/vendor/api.agni"]` before the first table. Package formatting and strict build formatting preserve those files. Lint checks still apply. Verify generation and hashes independently. Naming a file explicitly with `agni fmt FILE` is a request to format that file. Keep the existing `agni-fmt.toml` for formatter settings. A strict build reports a conflicting nested formatter when the workspace selects one.

Use a standalone comment immediately above the relevant declaration or statement for an intentional exception. This example assumes `"recursion.direct" = "error"` in the rules table.

```agni
module main;

fn countdown(n: i32): i32 {
    if (n <= 0) {
        return 0;
    }
    // agni:allow(recursion.direct) - The only caller starts at four and each call subtracts one.
    return countdown(n - 1);
}

fn main(): i32 {
    return countdown(4);
}
```

A reason is required for an error. This comment documents a decision and proves no bound. W0942 reports invalid, unknown, forbidden or unused exceptions. Migrate intentional prose by reviewing the actual finding, selecting one rule, and recording a real reason. Avoid converting a broad marker into a blanket exemption. Formatting never grants an exception.

### Restricting unsafe code by directory

For a performance-sensitive project that permits explicit unsafe operations only in a reviewed backend, start with strict builds, use an error across the project and narrow the local setting to a warning in that directory.

```toml
profile = "strict"

[rules]
"unsafe.explicit-block" = "error"

[[overrides]]
files = ["src/backend/**"]

[overrides.rules]
"unsafe.explicit-block" = "warn"
```

Use `forbid` at the workspace root if every member must reject explicit unsafe blocks without exceptions. Remove any weaker local overrides in that case. Neither configuration changes the language's requirements for performing an unsafe operation.

### Idiom checks

The following levels apply to all three profiles. These checks run on active, successfully checked code. Generated files skip idiom advice. Core lint rules and language checks still apply there. An entry marked **off** is available by name in `[rules]`. Use `agni lint --policy FILE --json` to check the selected level and origin.

| Code and rule | Level | Before | Suggested form and limits |
| --- | --- | --- | --- |
| W0943 `len_zero` | warn | `xs.len() == 0` | `xs.is_empty()` on a shared slice with the method in scope. Nonzero and reversed tests work too. A simple mapped comparison can be fixed automatically. |
| W0944 `manual_null_default` | info | `if let v = x { return v; } return fallback();` | `return x ?? fallback();` for an unchanged scalar. Only absence evaluates the fallback. |
| W0945 `collapsible_if` | info | `if (a) { if (b) { work(); } }` | `if (a && b) { work(); }` for two simple boolean tests without alternative arms. |
| W0946 `needless_bool_return` | info | `if (a) { return false; } return true;` | `return !(a);` for a plain boolean result. Simple forms can be fixed automatically. |
| W0947 `duplicate_guard_body` | info | `if (a) { return n; } if (b) { return n; }` | `if (a \|\| b) { return n; }` for identical plain returns of the same resolved value. |
| W0948 `branch_assignment` | off | `if (a) { n = 1; } else { n = 2; }` | `n = if (a) { 1 } else { 2 };` for the same local and matching scalar types. |
| W0949 `else_after_exit` | info | `if (a) { return 1; } else { return 2; }` | `if (a) { return 1; } return 2;` for single returns on both sides. A preceding path that can continue prevents this transformation. |
| W0950 `manual_try` | info | `match read(x) { ok(v) => v, err(e) => { return err(e); }, }` | `try read(x)` for an unchanged scalar success and the same error or one exact `wraps` step. No cleanup or logging may be skipped. |
| W0951 `redundant_result_rewrap` | off | `return ok(try read(x));` | `return read(x);` when the complete result types agree. Also recognizes an adjacent single binding. Optional promotion and borrowed results are excluded. |
| W0952 `manual_ok_or` | off | `if let v = x { return ok(v); } return err(Err.bad);` | `return x.ok_or(Err.bad);` if the method is visible and the error is a cheap unit variant. Constructed errors may need lazy evaluation and receive no suggestion. |
| W0953 `nested_success_path` | info | A result match with a scalar binding and return inside `ok` and an early return inside `err` | Bind the payload with `let v = match input { ok(n) => n, err(e) => { return err(e); }, };` and continue after the match. Preserve the original error action. |
| W0954 `collapsible_match` | off | `.some { item } => match item { .a => 1, .b => 2, },` | Use explicit arms `.some { item: .a } => 1,` and `.some { item: .b } => 2,` for exhaustive, unguarded unit variants in a copyable payload. |
| W0955 `manual_index_loop` | info | `for (i in 0..xs.len()) { sum += xs[i]; }` | `for (x in xs) { sum += *x; }` for a stable shared integer slice and one accumulation. This takes priority over W0920 for an equivalent counting loop. |
| W0956 `manual_while_range` | info | `var i: usize = 0; while (i < n) { sum += i; i += 1; }` | `for (i in 0..n) { sum += i; }` for a stable local upper bound and no subsequent counter use. |
| W0957 `manual_iterator_loop` | info | Repeatedly call `it.next()`, break on null, then unpack | `while let value = it.next() { sum += value; }` for a recognized infallible standard iterator. Keep distinct error, end and lookahead cases. |
| W0958 `reserve_after_new` | info | `var xs = ArrayList<u8>.new(); xs.reserve(n);` | `var xs = ArrayList<u8>.with_capacity(n);` for the default allocator and an inert size, including a stable slice length. |
| W0959 `adjacent_boolean_arguments` | info | `record(true, false)` | Shows the real parameter names and values for each consecutive group. Consider a named operation or options type. Flags may remain independent. Foreign calls, test functions and simple forwarding wrappers are excluded. |

Only W0943 and W0946 offer edits among these seventeen rules. Comments in the replacement span, uncertain mappings or a potentially removed method import can prevent a fix. For example, review `agni fix --code W0943,W0946 --dry-run`, then explicitly request the edits and recheck. Control flow, ownership, allocation and API suggestions always require review. Partial coverage is intentional. Silence cannot establish that a rewrite is equivalent.

A developer can opt into individual checks without enabling strict builds.

```toml
profile = "recommended"

[rules]
branch_assignment = "info"
manual_ok_or = "info"
redundant_result_rewrap = "warn"
```

## `agni fmt`

Check your changes with `agni fmt --check`. Omit `--check` to write formatted files.
The exit status is 0 for success, 1 for a check that found changes and 2 for an error.

| Command | Input and output |
|---|---|
| `agni fmt` | Format the current package's sources. |
| `agni fmt src tests/smoke.agni` | Walk the directory and format the named file. Directory walks skip links. |
| `agni fmt "@files.txt" --check` | Read one UTF-8 path per line relative to the current directory and report needed changes. |
| `agni fmt --stdin --stdin-filepath src/main.agni` | Read stdin and write formatted bytes to stdout. The logical path selects configuration. |
| `agni fmt --check --format json` | Write a structured package report for CI. |
| `agni fmt --help` | List valid operands, options and exit statuses. |

Place an `agni-fmt.toml` file in the source directory or an ancestor. The nearest
file wins. Use `--config PATH` to select a file explicitly. For example, this
configuration uses two spaces and Unix line endings.

```toml
indent_width = 2
line_width = 100
newline = "lf"
```

Supported profile and import-ordering settings:

- `profile = "standard" | "first-party"`: selects a base preset. Projects without
  `agni-fmt.toml` keep existing defaults (`"standard"`). `"first-party"` sets
  `indent_width = 4`, `line_width = 100`, `use_tabs = false`,
  `brace_style = "attached"`, `wrap = "width"`, `trailing_commas = "preserve"`,
  `newline = "lf"`, and `sort_imports = true`. Any explicit key in the same file
  overrides the profile value.
- `sort_imports = false | true`: when `true`, orders contiguous runs of imports
  deterministically (separating `pub import` and `import`, preserving blank-line
  group boundaries, attached comments, and `@target` conditions). Defaults to
  `false` under `"standard"`.

The formatter checks syntax, preservation of tokens and comments, and whether the
result is stable on a second pass. It checks all inputs before editing files.
A syntax or configuration failure leaves files untouched. Each replacement is
atomic per file, so a later write error can leave earlier replacements in place.

The executable includes both formatters. Human output with named operands or
stdin uses the Agni implementation by default. Package discovery without
operands and JSON output use the C++ implementation. For comparisons, set
`AGNI_FMT_ENGINE` to `agni` or `cxx` for named inputs. If the formatter cannot verify a
rewrite, it reports `F0001` and leaves the source unchanged. Check the reported
location and keep the original file when reporting a formatter issue.
The Agni lexer accepts at most 32 nested interpolated strings. Exceeding that
depth produces `E0002`. For formatting values in a running program, see
[Formatting text](29-formatting.md).

## `agni doc`

`agni doc` builds an API doc site for the package from its `///` doc comments into `build/doc/`.
The site is plain files: open `build/doc/index.html` in a browser, no server or network needed.

- `agni doc --out DIR`: write the site to `DIR` instead.
- `agni doc --open`: open `index.html` in the default browser when done.
- `agni doc --check-conventions` / `agni doc FILE.agni --check-conventions` (also on `check`):
  enforce constructor allocation conventions (`LD040`).

Pages: an overview (package name, version from `agni.toml`, module list), one page per module and per
struct / enum, an A-Z list of all items (`all.html`), a search box (hidden when JavaScript is off) and
a copy of each source file with line anchors. A doc heading whose id equals an item on the same page
(`## get` beside the method `get`) gets the id `doc-get`: `[x](#get)` links the item, `[x](#doc-get)` the
heading. `agni doc FILE.agni --format html --out DIR` is the same for
one file. `agni doc FILE.agni --format json` prints the data the site is built from.

When an inherent method and an interface implementation have the same name, link the
inherent method as `Client.dialect` and the implementation as `Client.WireDriver.dialect`.
The two methods have separate search results and page anchors. A method with only one
implementation keeps its original short anchor. Qualify a link when several interfaces
provide the method and the type has no inherent method of its own. When a field or enum
variant and a method share a spelling, use `BinaryOp.eq` for the value and
`BinaryOp.eq()` for the method.

## `agni lsp`

`agni lsp` is a language server over stdio. The Zed and VS Code extensions in `editors/` start it for you.
It gives diagnostics as you type, hover, go-to-definition, references, rename, completion, semantic
highlighting, inlay hints, code actions and formatting.

## `agni upgrade`

Run `agni upgrade --check` to check for a release without changing the installation.
`agni upgrade --check` respects the installation flavor: legacy installs look only for legacy
archives (`agni-<version>-<target>.(zip|tar.gz)`), and portable installs (identified by
`toolchain.json` with `"mode": "bundled"`) look only for matching portable archives
(`agni-<version>-portable-<slug>.(zip|tar.gz)`).

- **Legacy installs:** `agni upgrade` verifies the platform archive against `SHA256SUMS.txt`
  before in-place replacement. Use `--version VER` to select a release and `--force` to reinstall.
- **Portable installs (side-by-side only):** In-place mutation is always refused, even with
  `--force`, so the running toolchain remains immutable and available for rollback. Download and
  verify the new portable archive into a sibling directory, or pass `--stage-dir <new-sibling-dir>
  --expected-sha256 <64-hex-digest>` to stage and verify a complete sibling generation atomically.
  Unauthenticated remote portable downloads without `--expected-sha256` are refused fail-closed.
  Activate the new version by calling its `bin/agni` (or updating your shell/editor path); roll back
  by switching back to the previous sibling directory.

`--repo OWNER/REPO` selects a repository, and `--api-url URL` selects the release API.
See `agni help upgrade` for the command syntax.

## The `.agni/` directory

A standalone build uses `.agni/` under the working directory. A package build
uses the project directory. Keep generated outputs and caches out of version control.
The defaults include `.agni/build/` for native host outputs, `.agni/build/<target>/<profile>/`
for foreign cross-target outputs (Linux ELF binaries omit `.exe` even on Windows hosts),
and `.agni/compiler/` for compiler cache data. Use `--build-dir PATH` or `AGNI_BUILD_DIR`
to choose a project build directory. Check the selected directory before running `agni clean`.

## Why this design

- **Checked integer arithmetic stays on in `--release`, while `--unsafe-checks` turns off.** Optimization
  (`--release` / `--opt-level=2`) eliminates dead code and optimizes loops, but integer overflow (`P0001`),
  bounds checks (`P0006`), and range-checked casts (`P0004`) stay active so release builds never turn
  bugs into silent undefined behavior. Raw-pointer precondition checks (`P0008`, inside `unsafe`) default
  to `on` in dev and `off` in `--release` so tight unsafe kernels run at full speed unless you pass
  `--unsafe-checks=on`.
- **Panics restart the test runner rather than unwinding.** Because Agni panics abort rather than unwind the
  stack, `agni test` spawns/restarts test execution after a failed test so one panic never blocks or
  corrupts the rest of the suite.
- **Formatting checks** catch unsafe rewrites before saving. A preservation failure
  reports `F0001` and leaves the source unchanged.
- **Locked builds** require the current dependency selection. Add `--offline` in CI
  to prevent a network fetch.

## Coming from C, C++, and Rust

| Task | C / C++ | Rust | Agni |
|---|---|---|---|
| Compile single file | `clang foo.c -o foo` | `rustc foo.rs` | `agni build foo.agni` |
| Run single file | compile + `./foo` | compile + `./foo` | `agni run foo.agni` |
| New project / lib | manual + `CMakeLists.txt` | `cargo new` / `--lib` | `agni new foo` / `--lib` |
| Manifest & lockfile | `CMakeLists.txt` / `vcpkg.json` | `Cargo.toml` / `Cargo.lock` | `agni.toml` / `agni.lock` |
| Build / run / test | `cmake --build` / `ctest` | `cargo build` / `run` / `test` | `agni build` / `run` / `test` |
| Format & lint | `clang-format` + `clang-tidy` | `cargo fmt` + `cargo clippy` | `agni fmt` + `agni lint` / `--lint` |
| Docs & LSP | Doxygen + `clangd` | `cargo doc` + `rust-analyzer` | `agni doc` + `agni lsp` |
| Explain error code | compiler flags / docs | `rustc --explain E0382` | `agni explain E0202` |
| Sanitizers | `-fsanitize=address,thread` | `-Zsanitizer=address` (nightly) | `--sanitize=address\|thread\|fuzzer` |

## Watch-outs

- **Output binaries are named after `module`, not the file.** `agni build hello.agni` containing
  `module toolchain::hello;` writes `toolchain.hello.exe` (or `toolchain.hello` on Unix) under `.agni/build/`
  unless you pass `-o PATH`.
- **Unit tests compile unimported `src/` files; `--test` checks them all.** Normal `build` only loads
  modules reachable from the entry file, whereas `agni test` (and `agni check --test`) discovers every
  `.agni` module under `src/` so orphaned modules' `test` blocks still run.
- **Duplicate or malformed `test` names fail at compile time (`E0880`).** Empty test names, control
  characters in a test name, malformed `panics` codes, or two `test` blocks with the same name in one
  module are rejected with `E0880`.
- **Doc comment mistakes are checked when `--doc-check` is enabled (`E0700`–`E0711`).** Place a field’s
  `///` block above its first annotation or immediately above the field including its visibility.
  A second block on that field or an unattached block raises `W0701`. Missing public docs and
  unknown tags are warnings in packages and errors in `std`. Invalid `@param` or `@fails` references
  are errors everywhere. Missing failure coverage raises `W0706`.
  Group enum cases that share a contract with `/// @fails closed,cancelled Stops before delivery.`
  Use commas without spaces between case names. Give each group a shared explanation, including
  any caller-visible partial effects. A separate case can have its own `@fails` line.
  Unknown or repeated cases are errors. New cases still require documentation.
  For a non-enum error type, use one `@fails` line describing the failure.
- **Check the diagnostic code.** Invalid compiler options can produce `E0005`. Invalid formatter configuration produces `FMT0001`. Unknown sanitizer combinations or
  unsupported targets for a sanitizer fail with `E0816`.
- **`--tag` skips `tests/*.agni` integration programs.** Standalone files under `tests/` have no `@test::tag`
  metadata, so `agni test --tag foo` runs only tagged inline `test` declarations.
- **Build cache key includes `--unsafe-checks` and profile flags.** Switching `--unsafe-checks=on|off`
  or feature flags does not pollute cached objects from another configuration.
