# The toolchain

Crux ships two programs (canonical binaries `agnic` and `agni`, with `cruxc` and `crux` kept as
compatible aliases; likewise `agni.toml`/`agni.lock`/`.agni/` and legacy `crux.toml`/`crux.lock`/`.crux/`):

- `cruxc` (`agnic`), the compiler. It takes one entry file and compiles it plus the modules it imports.
- `crux` (`agni`), the project tool. It reads an `agni.toml` / `crux.toml` package, resolves dependencies, and drives `cruxc`. It also
  hosts the formatter (`crux fmt`), doc generator (`crux doc`), diagnostic explainer (`crux explain`), and the language server (`crux lsp`).

`cruxc --help` (`agnic --help`) and `crux --help` (`agni --help`) print the full option lists; this chapter covers the everyday ones.

## Mental model: compiler vs. project tool

If you are new to compiled languages, it helps to separate two layers:

- **The compiler (`agnic` / `cruxc`) works on a module graph.** You hand it one entry `.agni` file (and optionally
  `--module-root DIR` so it knows where `import a::b;` lives). It loads only the modules reachable from that entry
  file, runs five stages — **loading → type-checking → borrow-checking → codegen → linking** — and emits one native
  executable, object files, or a library.
- **The project tool (`agni` / `crux`) works on a package.** A real project has external dependencies, build
  profiles (`dev` vs `release`), unit tests scattered across modules, integration tests under `tests/`, and generated
  documentation. `agni` reads `agni.toml` and `agni.lock`, sets up module roots and flags, caches per-module work,
  and invokes the compiler for you.

Think of `agnic` like `rustc` or `clang`, and `agni` like `cargo` or `CMake` + `ctest` + `clang-format` combined into
one binary.

## `cruxc`: one file in

| Command | What it does |
|---|---|
| `cruxc check FILE.agni` | parse, type-check and borrow-check; no code generated |
| `cruxc build FILE.agni [-o PATH] [--release]` | build a native executable |
| `cruxc run FILE.agni [--release]` | build, then run it; the exit code is the program's |
| `cruxc capabilities [--format json]` | what this compiler supports (features, targets) |

`cruxc build|run FILE.agni --sanitize=address` builds with AddressSanitizer (Windows and Linux); on
Windows its runtime DLL is copied beside the executable. `--sanitize=thread` (Linux only) builds with ThreadSanitizer
([chapter 23](23-threads.md#finding-data-races---sanitizethread)). A sanitizer this compiler or
target cannot build is `E0816`.
`--unsafe-checks=on|off` turns the raw pointer run-time checks (`P0008`, [chapter 14](14-unsafe-raw-memory.md#unsafe-checks))
on or off; they are on by default and off with `--release`. The setting is part of the build cache key.
`--deny-panic-from=SYM,..` (with an optional `--panic-allowlist=FILE`) on `check`, `build` and `run`
proves the named `export C fn`s reach no panic (`E0613`, [chapter 17](17-c-interop.md#proving-an-entry-never-panics---deny-panic-from)).

Every example in this manual is checked with exactly these commands. Take a file:

```crux run expect-exit=7
module toolchain::hello;

fn main(): i32 {
    return 7;
}
```

- `cruxc check hello.agni` prints nothing and exits 0 when the program is valid.
- `cruxc build hello.agni` writes `.crux/build/toolchain.hello.exe` under the current directory: the binary is
  named after the module, not the file (`-o PATH` picks the path). Debug builds are the default; `--release`
  turns on optimization. Arithmetic stays checked in both.
- `cruxc run hello.agni` builds and runs it; here the exit code is 7.

Useful options:

- `--format json` (check / build): diagnostics as one JSON document on stdout, for tools and editors. Each
  entry has `code`, `severity`, `message` and a `primary_span` (file, line, column, byte range).
- `--module-root DIR`: where imported modules are found (below).
- `--cache-root DIR`: where the build cache lives (default `.crux/compiler` under the current directory).
- `--target NAME` checks for another target. Use `--emit-obj` to generate
  objects for any [supported profile](12-targets.md). Only the host profile
  links an executable.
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

```crux file=geometry/area.agni
module geometry::area;

pub fn rectangle(width: i32, height: i32): i32 {
    return width * height;
}
```

```crux run expect-exit=24 file=main.agni
module toolchain::shapes;

import geometry::area;

fn main(): i32 {
    return area::rectangle(4, 6);
}
```

`cruxc run main.agni --module-root .` builds both. Only `pub` items are visible from other modules; chapter 10
covers imports, aliases and visibility.

## `crux`: projects

`crux new hello` creates a package:

```text
hello/
  crux.toml      package manifest
  crux.lock      resolved dependency graph (commit it)
  .gitignore     ignores /.crux/
  src/main.agni    entry file
```

`crux.toml` names the package and its entry file:

```text
[package]
entry = 'src/main.agni'
name = 'hello'
version = '0.1.0'
```

`crux new mylib --lib` makes a library instead (`src/lib.agni`, no `main`).

Inside the package directory:

| Command | What it does |
|---|---|
| `crux check` | check the package and its dependencies |
| `crux build [--release]` | build to `.crux/build/dev/` (or `.crux/build/release/`); a library (`src/lib.agni`) is checked, no executable |
| `crux run [--release]` | build, then run the entry program |
| `crux test [FILTER] [--fail-fast] [--release]` | run the package's `test` declarations, then every `tests/*.agni` program. Programs can import the package by name when it makes a valid alias. Use `import my_lib;` for `my-lib`. Reserved names such as `std` get no alias. Use `--fail-fast` to stop at the first failure |
| `crux add ALIAS --path DIR` | add a local path dependency, imported as `ALIAS` |
| `crux add ALIAS --git URL --rev HASH` | add a git dependency pinned to a full commit hash |
| `crux update [ALIAS]` | rewrite `crux.lock` from the manifests; `ALIAS` fetches that git dependency again |
| `crux fetch`, `--locked`, `--offline` | prepare / freeze the lock; never fetch silently |
| `crux explain CODE` | print a full explanation and example for any diagnostic (`E0202`, `P0001`, ...) |
| `crux lint [--deny-warnings]` | run lint checks across the package |
| `crux fix [--dry-run]` | apply automatic fixes and migrations |
| `crux symbolize EXE [LOG]` | resolve panic stack addresses to `function` at `file:line` |
| `crux clean` | remove build artifacts under `.agni/build` / `.crux/build` |
| `agni upgrade` (`agni self-update`) | check or install the latest Agni toolchain release |

Use a local path or a Git dependency. The manifest reader rejects a
`registry` field in a dependency table with `PKG0901`.

### Progress

On a terminal, `crux build`, `crux run`, `crux test` and `cruxc` keep one stderr line updated with the stage,
its count and the unit being worked on:

```text
[ 37/412] checking std.hash
[ 12/140] testing app::parse_header  3 failed  4.1s
```

The stages are loading, checking, borrow-checking, codegen (cached code units counted apart) and linking;
`crux test` adds a testing stage and a summary line (passed / failed / skipped, wall time, the slowest
tests). The line is cleared before any diagnostic or test result is printed and at exit.

`--progress=auto` (the default) shows it only when stderr is a terminal, `TERM` is not `dumb`, `CI` is not
set and the output is not `--format json`; anywhere else nothing changes. `--progress=always` forces it:
off a terminal it prints one plain line per finished stage instead (`progress: check 412/412 31 ms`).
`--progress=never` turns it off. The `CRUX_PROGRESS` environment variable takes the same values when the
flag is not given.

### Tests

A `test` declaration is a module item with a string name and a body. It sits next to the code it tests
(it can call private functions) and is compiled only by `crux test`: `crux build` checks it but leaves it
out of the program, so tests cost nothing in a normal build.

```crux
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

```crux run expect-panic="assertion failed: sizes match (1 + 1 == 3)"
module main;

fn main(): i32 {
    assert(1 + 1 == 3, "sizes match");
    return 0;
}
```

A test passes when its body returns. `panics P0001` turns it around: the test passes only when the body
stops with that panic code, and fails if it returns or panics with another code. Test names are unique per
module (`E0880`).

`crux test` builds the package with `cruxc --test`, runs the tests in source order and prints one line
each, then a summary. It runs the tests of every module under `src/`, including modules nothing imports:
a test build loads them all.

```text
test main::adds two numbers ... ok
test main::overflow is caught ... ok
test result: ok. 2 passed; 0 failed; 0 skipped; 0 filtered out
```

A panic stops the test program (there is no unwinding), so after a failed test `crux test` starts the
program again at the next test; one failure never hides the rest. `crux test NAME` runs only the tests
whose `module::name` contains `NAME`, and only the test programs whose file stem contains it (`smoke` for
`tests/smoke.agni`); `--exclude NAME` (repeatable) leaves out both by the same rule, and `--tag TAG` runs
only tagged tests, so no test program (programs have no tags). `--format json` adds `test_cases` (module, name, expected panic,
status, message, the test's own stdout / stderr) and `test_summary` to the JSON report. Any failure exits
1 (`PKG0010`).

A test that cannot run here (no GPU, no network) calls `std::test::skip("reason")`: the test ends at once and
is reported as `skipped: reason`, counted apart from passes and failures (`"status": "skipped"`, summary
`skipped`). A skip never fails the run. Outside `crux test` the call prints the reason line and exits 77.

### Test programs

A test program is a plain file in `tests/` with `fn main(): i32`; returning non-zero fails it. `crux test`
runs them after the `test` declarations, several at once, and shows each one's output in file order,
followed by a status line (`program tests/smoke.agni ... ok`, or `FAILED (exit 3)`). A failure (a unit test
or a program) never stops the run: every program runs, then `program result:` counts them and lists each
failed one with its exit code. The run exits 1 when a unit test failed, else with the first failed
program's exit code (`PKG0010`). `--fail-fast` stops at the first failure instead: after failed unit
tests no program runs, and no program after a failed one starts or is shown. A minimal `tests/smoke.agni`:

```crux run
module smoke;

fn main(): i32 {
    return 0;
}
```

## `crux fmt`

`crux fmt` formats every `.agni` file of the package in place. One style, few options; it never changes
what a program means (it re-parses and checks its own output before writing). If this check
fails, the formatter reports `F0001` and leaves the file unchanged.

- `crux fmt FILE|DIR|@LIST`: format the named files instead.
- `crux fmt --check`: report files that need formatting, exit 1, change nothing (for CI).
- `crux fmt --stdin --stdin-filepath PATH`: format stdin to stdout (editors use this).

Every block in this manual is in `crux fmt` style.

## `crux doc`

`crux doc` builds an API doc site for the package from its `///` doc comments into `build/doc/`.
The site is plain files: open `build/doc/index.html` in a browser, no server or network needed.

- `crux doc --out DIR`: write the site to `DIR` instead.
- `crux doc --open`: open `index.html` in the default browser when done.
- `crux doc --check-conventions` / `cruxc doc FILE --check-conventions` (also on `check`):
  enforce constructor allocation conventions (`LD040`).

Pages: an overview (package name, version from `crux.toml`, module list), one page per module and per
struct / enum, an A-Z list of all items (`all.html`), a search box (hidden when JavaScript is off) and
a copy of each source file with line anchors. A doc heading whose id equals an item on the same page
(`## get` beside the method `get`) gets the id `doc-get`: `[x](#get)` links the item, `[x](#doc-get)` the
heading. `cruxc doc FILE --format html --out DIR` is the same for
one file; `cruxc doc FILE --format json` prints the data the site is built from.

## `crux lsp`

`crux lsp` is a language server over stdio. The Zed and VS Code extensions in `editors/` start it for you.
It gives diagnostics as you type, hover, go-to-definition, references, rename, completion, semantic
highlighting, inlay hints, code actions and formatting.

## `agni upgrade`

`agni upgrade` (alias `agni self-update`) updates an installed Agni toolchain (`bin/agni`, `bin/agnic`,
sibling tools, `stdlib/`, `lib/`, and `share/`) in place from GitHub Releases.

```text
agni upgrade [--check] [--version VER] [--force] [--repo OWNER/REPO] [--api-url URL]
```

- `--check`: query the latest (or `--version`) release without downloading or modifying files.
- `--version VER`: install a specific release version such as `0.5.0` or `v0.5.0`.
- `--force`: reinstall even if the target version matches the currently installed toolchain.
- `--repo OWNER/REPO`: override the GitHub release repository (default: `willramanand/agni`).
- `--api-url URL`: override the GitHub API base URL (or set `AGNI_UPGRADE_API_URL`, e.g. for local mirrors or mock testing).

Before replacing any files, `agni upgrade` downloads `SHA256SUMS.txt` alongside the platform archive
(`agni-<ver>-windows-x64.zip`, `agni-<ver>-linux-x64.tar.gz`, `agni-<ver>-macos-arm64.tar.gz`, or
`agni-<ver>-macos-x64.tar.gz`) and verifies the archive's SHA-256 digest. On Windows, the running
`agni.exe` is moved aside to `agni.exe.old` during replacement and cleaned up automatically on the next
`agni` invocation.

## The `.crux/` directory

Build output and caches live in `.agni/` (legacy `.crux/`, inside the package for `agni`/`crux`, under the current directory for
`agnic`/`cruxc`): `.agni/build/` holds executables, `.agni/compiler/` the per-module cache that makes rebuilds fast.
It is safe to delete; the next build recreates it. Keep it out of version control.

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
- **Self-verifying formatter (`F0001`).** Before `fmt` overwrites a source file, it re-parses and checks the
  formatted AST to guarantee formatting never alters program semantics.
- **Lockfiles never fetch behind your back.** `agni fetch` updates network state explicitly, while `check`,
  `build`, and `test` support `--locked` and `--offline` for reproducible CI.

## Coming from C, C++, and Rust

| Task | C / C++ | Rust | Agni (`agni` / `agnic`) |
|---|---|---|---|
| Compile single file | `clang foo.c -o foo` | `rustc foo.rs` | `agnic build foo.agni` (`cruxc build`) |
| Run single file | compile + `./foo` | compile + `./foo` | `agnic run foo.agni` |
| New project / lib | manual + `CMakeLists.txt` | `cargo new` / `--lib` | `agni new foo` / `--lib` |
| Manifest & lockfile | `CMakeLists.txt` / `vcpkg.json` | `Cargo.toml` / `Cargo.lock` | `agni.toml` / `agni.lock` (or `crux.*`) |
| Build / run / test | `cmake --build` / `ctest` | `cargo build` / `run` / `test` | `agni build` / `run` / `test` |
| Format & lint | `clang-format` + `clang-tidy` | `cargo fmt` + `cargo clippy` | `agni fmt` + `agni lint` / `--lint` |
| Docs & LSP | Doxygen + `clangd` | `cargo doc` + `rust-analyzer` | `agni doc` + `agni lsp` |
| Explain error code | compiler flags / docs | `rustc --explain E0382` | `agni explain E0202` |
| Sanitizers | `-fsanitize=address,thread` | `-Zsanitizer=address` (nightly) | `--sanitize=address\|thread\|fuzzer` |

## Watch-outs

- **Output binaries are named after `module`, not the file.** `agnic build hello.agni` containing
  `module toolchain::hello;` writes `toolchain.hello.exe` (or `toolchain.hello` on Unix) under `.agni/build/`
  unless you pass `-o PATH`.
- **Unit tests compile unimported `src/` files; `--test` checks them all.** Normal `build` only loads
  modules reachable from the entry file, whereas `agni test` (and `agni check --test`) discovers every
  `.agni` module under `src/` so orphaned modules' `test` blocks still run.
- **Duplicate or malformed `test` names fail at compile time (`E0880`).** Empty test names, control
  characters in a test name, malformed `panics` codes, or two `test` blocks with the same name in one
  module are rejected with `E0880`.
- **Doc comment mistakes are checked when `--doc-check` is enabled (`E0700`–`E0711`).** Detached `///`
  blocks (`W0701`), `@param` mismatches (`W0702`), `@fails` mismatches (`W0704`/`W0706`), or unknown tags
  (`W0707`) show up as warnings in normal packages and hard errors (`E07xx`) in `std` modules.
- **Invalid CLI flags or formatter config fail with `E0005`.** Unknown sanitizer combinations or
  unsupported targets for a sanitizer fail with `E0816`.
- **`--tag` skips `tests/*.agni` integration programs.** Standalone files under `tests/` have no `@test::tag`
  metadata, so `agni test --tag foo` runs only tagged inline `test` declarations.
- **Build cache key includes `--unsafe-checks` and profile flags.** Switching `--unsafe-checks=on|off`
  or feature flags does not pollute cached objects from another configuration.
