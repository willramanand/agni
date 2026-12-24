# The Agni Technical Manual

This manual is the **authoritative technical reference** for Agni: semantics, memory layout, ABI lowering,
ownership and borrowing rules, deterministic cleanup, and diagnostic codes.

- **New to Agni?** Start with the step-by-step **Language Tour** ([`docs/tour/README.md`](https://github.com/willramanand/agni/blob/main/docs/tour/README.md),
  or [`/tour`](https://agnilang.org/tour) on agnilang.org) for a beginner-first guided walkthrough.
- **Need compiler, layout, or diagnostic detail?** Stay here in `docs/manual/`, beginning with
  [Language overview and architecture](01-tour.md) or the [installation steps](02-toolchain.md#installation).

The [toolchain chapter](02-toolchain.md) covers standalone files, packages, the [terminal menu](02-toolchain.md#terminal-menu)
and [source formatting](02-toolchain.md#agni-fmt). The [language specification](https://github.com/willramanand/agni/blob/main/docs/Agni_Language_Spec.md) defines the formal language rules.

The manual test runner checks the Agni examples according to their fence annotations.
To build the offline HTML manual, run `python scripts/build_manual.py` and open `build/manual-site/`.

## Chapters

### Core Reference (Language Semantics)

| # | Chapter | Status |
|---|---|---|
| 01 | [Language overview and architecture](01-tour.md) | written |
| 02 | [Using `agni` for files, packages and formatting](02-toolchain.md) | written |
| 03 | [Types and numeric checks](03-types.md) | written |
| 04 | [Structs and methods](04-structs-methods.md) | written |
| 05 | [Ownership and moves](05-ownership.md) | written |
| 06 | [Borrowing and `from`](06-borrowing.md) | written |
| 07 | [Cleanup: `defer` and destructors](07-cleanup.md) | written |
| 08 | [Optionals, enums and `match`](08-optionals-enums.md) | written |
| 09 | [Errors: `fails` and `try`](09-errors.md) | written |
| 10 | [Modules, `pub` and imports](10-modules.md) | written |
| 11 | [Arrays, views, and `params` variadics](11-arrays-views.md) | written |
| 13 | [Reading diagnostics](13-diagnostics.md) (error code index) | written |
| 16 | [Operators on your own types (`std::ops`)](16-operators.md) | written |
| 18 | [Functions as values: `fn(A): R` and closures](18-closures.md) | started (R4d d2) |
| 19 | [Collections: `ArrayList`, hashing](19-collections.md) | started (R5.4c, R5.10a) |
| 20 | [Input, output and exit: `std::io`, `std::process`](20-io.md) | started (R6a.2a) |
| 21 | [OS and files: `std::env`, `std::path`, `std::fs`](21-os-files.md) | written (R6a.5) |
| 29 | [Formatting text: `$".."` holes and `std::fmt`](29-formatting.md) | started (R5.9b) |

### Advanced Reference (Systems, Concurrency, Interop & Metaprogramming)

| # | Chapter | Status |
|---|---|---|
| 12 | [Targets and `@target`](12-targets.md) | written |
| 14 | [Unsafe and raw memory](14-unsafe-raw-memory.md) | written |
| 15 | [Interior mutability: `InteriorMut`, `Cell`](15-interior-mutability.md) | written |
| 17 | [C interop: `extern C` / `export C`](17-c-interop.md) | started (R6a.1) |
| 22 | [Atomics and statics: `std::atomic`, `static`](22-atomics.md) | written (H4.5) |
| 23 | [Threads: `std::thread`](23-threads.md) | started (R8.1) |
| 24 | [SIMD: `Simd<T, N>`](24-simd.md) | started (H7.3) |
| 25 | [Native interop: COM, `BSTR`, binding overlays](25-native-interop.md) | written (H9.6) |
| 26 | [Async: `std::task`, `async fn`, `await`, `pin`](26-async.md) | started (R9) |
| 27 | [User annotations and `const for`](27-annotations.md) | written (UA) |
| 28 | [Networking, cryptography, and compression](28-net-crypto-compress.md) | written (NC) |

## "Which one" tables (D-C222)

These chapters compare the available tools for each task.

- Cleanup (ch 07, with R4b b4 / b5): destructor `drop T { }` / `defer` / `linear` must-finish (`errdefer` cut, SA.8).
- Interior mutability (ch 15): `InteriorMut` / `Cell` / `Atomic` / `Mutex` / `Once` / `MainThread` / `Shared` +
  `Weak` / `Store` + `Handle`. Ch 15 has the GE.1b table; later rows join it as each type lands.
- Calls (functions chapter, with V0 / L): plain parameters / options struct with field defaults + contextual
  initializer (L6 cut, D-C200) / `params` variadics / `$"..."` handlers.

## Authoring rules (short)

- The `manual-doctest` suite reads each Agni fence. Mark its mode in the opening line with
  `compile` (default), `run`, `run expect-exit=N`, `run expect-output` (followed by an `output` block),
  `expect-error=E0204`, `run expect-panic="integer overflow"`, or `ignore`.
- A block is a whole file. Start a compiler restriction paragraph with
  `**Not yet (E0901)**`, using the actual code. Follow it immediately with
  a minimal `agni expect-error=E0901` example. For a group of files put the
  matching code on the last block. Include a working example nearby.
  Describe proposed features as planned and point readers to their design.
- Change a chapter in the same commit as the feature it describes.
- Use `expect-output` when the text printed by a program matters. See the
  [formatting examples](29-formatting.md).
- Multi-file example: back-to-back blocks with `file=path/x.agni` (only blank lines between) form one module tree;
  the last one is the entry file and carries the mode. Any prose between two `file=` blocks starts a new example.

## Live examples

These blocks are run by `manual-doctest`, so they double as a check of the runner against the real compiler.

A program that only has to type-check (`agni`, `agni compile`):

```agni
module manual::check;

fn double(value: i32): i32 {
    return value * 2;
}

fn main(): i32 {
    return double(21);
}
```

`main(): i32` is the process exit code today, so `run expect-exit=N` is the output check:

```agni run expect-exit=42
module manual::exit;

fn main(): i32 {
    return 42;
}
```

A rejected program names its diagnostic code, never its message:

```agni expect-error=E0102
module manual::mismatch;

fn main(): i32 {
    let flag: i32 = true;
    return flag;
}
```

A runtime trap names its category:

```agni run expect-panic="integer overflow"
module manual::overflow;

fn increment(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = increment(255);
}
```
