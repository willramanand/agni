# Language overview and architecture

> **New to Agni?** For a beginner-first, step-by-step introduction, read the
> [Language Tour](https://github.com/willramanand/agni/blob/main/docs/tour/README.md) (also published at [`/tour`](https://agnilang.org/tour)).
> This chapter is the technical entry point to the Agni Technical Reference Manual for experienced
> systems programmers.

Agni is a compiled, statically typed systems language with explicit ownership, zero-runtime borrow
checking without lifetime variables, checked arithmetic across all build modes, and deterministic
destruction without unwinding or garbage collection.

## Compilation pipeline

Every `agni check`, `agni build`, and `agni run` invocation drives a staged pipeline with strict
error gating between semantic passes:

```text
  source (.agni)
    ──► parse (syntax; error recovery, E00xx)
    ──► resolve (modules, imports, names, visibility; E0100..E0116)
    ──► sema (types, coercions, interfaces, const eval, store plans; E0102..E0501)
    ──► borrow (ownership states, loans, from provenance, linearity, pinning; E0201..E0213)
    ──► MIR / IR lowering (checked arithmetic, drop flags, monomorphization, ABI classification)
    ──► codegen: FastX64 (eligible debug/unoptimized x64) | LLVM (optimized & multi-target)
    ──► link (native binary / object emission; E9001..E9002)
```

- **Stage gating:** `borrow` runs only when `types` succeeds (`ownership: "not_run"` in `--format json`
  when earlier stages fail). Parser recovery allows `types: "partial"` to report type errors across
  unrelated declarations.
- **FastX64 vs. LLVM:** When the target, optimization level, and CGU satisfy `FastX64Eligible`,
  unoptimized x64 builds lower straight through the native `FastX64` backend with CodeView/DWARF line
  info. Optimized builds, cross-targets, and ineligible CGUs emit through LLVM.
- **Machine-readable diagnostics:** `--format json` emits schema `1.1` by default or `1.2` with
  `--diagnostics-version 1.2` (`kind`: `"proven"` / `"conservative"` / `"unsupported"` / `"config"`,
  `rule`, `attempted`, `origin[]`). See [Reading diagnostics](13-diagnostics.md).

## Type and ownership taxonomy

Every Agni type belongs to one or more capability classes checked statically:

| Category | Representative types | Copy vs. Move | Heap/Static storage | Destructor / Finish |
|---|---|---|---|---|
| **Scalar / primitive** | `i8`..`i128`, `u8`..`u128`, `isize`, `usize`, `f16`, `bf16`, `f32`, `f64`, `bool`, `char`, `void` | `Copy` | Allowed | None |
| **Non-returning** | `never` (return type only) | N/A | N/A (`E0102` outside result) | Diverges (`E0815` if path returns) |
| **Value aggregate** | `struct`, `enum`, `T[N]`, `distinct` | `Copy` iff all fields `Copy` and no `drop fn` (`pub` requires explicit `impl Copy`) | Allowed | Optional `drop fn` |
| **Unique heap owner** | `own T` (`new T { ... }`, `try new T { ... }`) | Move-only (explicit `move` required except return) | Allowed | Frees allocation + drops `T` |
| **Shared/mutable borrow** | `&T` (`Copy`), `&mut T` (move-only), `Slice<T>`, `SliceMut<T>`, `StringView`, `CStr`, `WStr` | `&T`/shared views `Copy`; `&mut T`/`SliceMut` move-only | Forbidden (`E0207`) | None |
| **Borrowed aggregate** | `ref struct`, `ref enum`, `Wrap<ref T>` (when instantiated with borrow) | `Copy` iff only shared borrows + `Copy` fields + no `drop fn` | Forbidden (`E0207`) | Optional `drop fn` (extends loans to scope exit) |
| **Linear obligation** | `linear struct`, `linear enum`, `linear ref struct`, `Result<linear T, E>` | Move-only; must be consumed on success paths (`E0208`) | Allowed (unless `ref`); `new` forbidden (`E0208`) | Optional rollback `drop fn` (required across `await`) |
| **C ABI record** | `c struct`, `c union`, `c enum`, `c opaque`, `c_*` | `Copy` (`c opaque` unsized, pointer-only `E0607`) | Allowed | `drop fn` forbidden (`E0609`) |
| **Raw pointer** | `T*`, `const T*`, `void*`, `T*?` | `Copy` | Allowed (unsafe deref `E0830`) | None |

Key lexical invariants:

- **Explicit signatures, local inference:** `fn` parameter and return types are always written (omitting
  the return type means `void`). Locals infer types from required initializers (`let` immutable, `var`
  mutable; uninitialized local is `E0901`).
- **Module vs. member separator:** `::` walks module paths and type-level items (`Type::create`,
  `Enum::variant`, `T::Item`); `.` accesses instance fields and methods.
- **No same-block shadowing:** Redeclaring a name in the same block is `E0101`; inner `{ ... }` blocks
  may shadow outer bindings.
- **Strict `bool` conditions:** No integer or pointer truthiness (`E0102`).
- **Non-returning `never`:** Valid only as a function return type; a body that can fall through or
  `return` fails `E0815`.

```agni expect-error=E0104
module tour::immutable;

fn main(): i32 {
    let count = 1;
    count = 2;
    return count;
}
```

```agni expect-error=E0815
module tour::never_returns;

fn stop(flag: bool): never {
    if (flag) {
        while (true) {
        }
    }
}

fn main() {
}
```

## Evaluation order and temporary drop timing

- **Strict left-to-right evaluation:** Operands, function arguments, struct initializer fields (with
  `..base` in copy-update literals evaluated last), and `$"..."` interpolation holes always evaluate
  left to right.
- **Lexical undo stack:** At block exit (fallthrough, `return`, `break`, `continue`, `try`), live local
  destructors and lazy `defer` statements execute in reverse registration order. `return expr;`
  evaluates `expr` *before* the enclosing block's cleanup runs.
- **Temporary drop timing (`if` / `if let` vs. `match`):** `if (cond)` and `if let name = ..` drop
  condition/scrutinee temporaries **before** entering either arm (bind a guard such as `Mutex::lock()`
  to a local first when it must cover the arm), whereas `match` and `if let .variant = ..` keep
  scrutinee temporaries alive **through** the matched arm (see [chapter 8](08-optionals-enums.md)).
- **Statement-form `if` expressions:** `if` / `if let` expressions whose arms contain statements, loops,
  or jumps lift ahead of their enclosing statement. Inside a larger expression, only constants and
  immutable `let` bindings may appear to the left of such an `if`; otherwise bind it with `let` first
  (`E0901`). All-leaving `if` expressions require an expected type context (`E0102`).

```agni run expect-exit=11
module tour::eval_and_flow;

fn doubled(score: i32?): i32 {
    return if let s = score { s * 2 } else { 0 };
}

fn main(): i32 {
    var total = 0;
    rows: for (var row = 0; row < 4; row += 1) {
        for (var col = 0; col < 4; col += 1) {
            if (col > row) { continue rows; }
            if (row * col == 6) {
                total = row + col + 2;
                break rows;
            }
        }
    }
    return total + doubled(2);
}
```

Loop label diagnostics: labels apply only to `while` and `for` (`E0913`), unknown targets are `E0910`,
shadowing an enclosing loop label is `E0911`, and unused labels are `E0912`:

```agni expect-error=E0912
module tour::unused_label;

fn main() {
    outer: while (false) {
    }
}
```

## Checked arithmetic semantics

Integer `+`, `-`, `*`, `/`, `%`, and unary `-` trap identically in debug and release builds rather than
wrapping silently or invoking undefined behavior. Constant-folded failures are rejected at compile time
(`E0501`); runtime failures print `file:line:col: PNNNN: category` to stderr and terminate with exit
code `3` (no unwinding).

| Failure | Compile-time | Runtime |
|---|---|---|
| Result out of range (incl. unsigned underflow, `MIN / -1`, unsigned `-x` for `x != 0`) | `E0501` | `P0001: integer overflow` |
| Division or remainder by zero | `E0501` | `P0002: division by zero` |
| Shift count negative or `>=` bit width | `E0501` | `P0003: shift count out of range` |
| Checked `as` conversion out of range (or float NaN/Inf/overflow) | `E0501` | `P0004: conversion out of range` |

Use `+%`, `-%`, `*%` (and compound forms) for explicit modular two's-complement wrap, or `std::math`
saturating/checked methods and bit-reinterpretation helpers (`cast_signed`, `cast_unsigned`, `to_bits`,
`from_bits`). See [chapter 3](03-types.md).

```agni run expect-panic="integer overflow"
module tour::overflow;

fn next(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = next(255);
}
```

## Constants and static evaluation

Module-level `const` bindings require an explicit type and a compile-time constant initializer (scalars,
arrays, struct literals, `null` of an optional type, or constant `StringView` literals). Each use
materializes a fresh copy, so constants may be referenced before declaration.

**Not yet (E0901)** A constant array element cannot call a user-defined function.
Use a constant expression for each element.

```agni expect-error=E0901
module tour::constant_call;

fn two(): i32 { return 2; }
const STEPS: i32[2] = [1, two()];
```

## Technical reference map

| Chapters | Domain |
|---|---|
| [02](02-toolchain.md) | CLI driver, packages (`agni.toml`), formatting (`agni fmt`), tests, benchmarks |
| [03](03-types.md) | Scalar representations, checked/wrapping/saturating ops, conversions, `distinct`, UTF-8 text |
| [04](04-structs-methods.md) | Struct layout/ABI, methods, receivers, `Copy`, generics, interfaces, dynamic dispatch (`&I`, `own I`) |
| [05](05-ownership.md) | Ownership state machine, explicit `move`, partial moves, destructuring, `E0201`–`E0207` |
| [06](06-borrowing.md) | Loan lattice, disjoint paths, `from` provenance, `ref struct`/`<ref T>`, `StorePlan`, NLL |
| [07](07-cleanup.md) | Destruction order, `defer`, `drop fn` constraints, `linear` obligations, `E0126`/`E0208`/`E0210` |
| [08](08-optionals-enums.md) | `T?`, enum representation, exhaustiveness, pattern binding, `if let` vs `match` drop timing |
| [09](09-errors.md) | `Result<T, E>`, `fails E`, `try`, one-step `wraps`, borrowed errors, `Result<linear T, E>` |
| [10](10-modules.md)–[13](13-diagnostics.md) | Modules/visibility, arrays/views/`params`, `@target`, full diagnostic index |
| [14](14-unsafe-raw-memory.md)–[17](17-c-interop.md) | `unsafe`/raw memory/layout directives, interior mutability, `std::ops`, C ABI interop |
| [18](18-closures.md)–[21](21-os-files.md) | Closures/call interfaces, collections, `std::io`/`std::process`, `std::env`/`std::path`/`std::fs` |
| [22](22-atomics.md)–[29](29-formatting.md) | Atomics/statics, threads, SIMD, native interop, async/pinning, annotations/`const for`, net/crypto, formatting |
| [Agni_Language_Spec.md](https://github.com/willramanand/agni/blob/main/docs/Agni_Language_Spec.md) | Formal normative language specification |
