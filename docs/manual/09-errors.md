# Errors: `fails` and `try`

Recoverable errors are values, as in Rust: a function that can fail says so in its signature, callers must
handle the result, and `try` passes an error up. There are no exceptions. Bugs (overflow, bad index) are
traps instead (chapter 3).

## Mental model

If you are new to systems error handling, separate **expected failures** from **program bugs**:

- **A recoverable error is a normal return value.** When parsing user input or opening a file, failure is
  an expected outcome. Writing `fn parse(): i32 fails ParseError` means the function returns a
  `Result<i32, ParseError>` holding either `ok(value)` or `err(error)`.
- **Nothing jumps invisibly.** Unlike exceptions (`throw`/`catch`), a function call cannot secretly bypass
  the lines below it unless you write `try` at the call site. Every point where a function can exit early
  is visible right in the source.
- **`try` is shorthand for "unwrap or return the error."** `let v = try read_value(true);` checks the
  returned `Result`: on `ok(x)` it evaluates to `x`; on `err(e)` it runs `defer`s and destructors and
  immediately returns `err(e)` from the enclosing function.
- **Unrecoverable bugs trap (`P000N` / `assert`).** Integer overflow, out-of-bounds indexing, and failed
  `assert`s mean the program logic broke, so they stop immediately with a panic rather than returning an error.

## `Result<T, E>` representation and `fails E` desugaring

- **Type identity:** `T fails E` is exact syntactic sugar for the built-in tagged union `Result<T, E>` (with `void fails E` === `Result<void, E>`). Its representation is a discriminant tag (`ok` vs `err`) plus a union payload sized/aligned for `max(T, E)`.
- **Constructors:** `ok(value)` (`ok()` for `void`) and `err(error)` construct `Result<T, E>` values directly in an expected `Result` context with zero heap allocation.
- **`try` desugaring:** `let x = try expr;` evaluates `expr` once and branches on its tag:
  - `ok(v)` yields `v` inline.
  - `err(e)` runs the enclosing block's undo stack (`defer` and live local destructors in reverse order; rollback `drop fn` runs on live `linear` locals), wraps `e` via one-step `wraps` if the enclosing `fails` error enum declares a matching variant, and returns `err(...)`.
- **`wraps` is strictly one-step:** Only a direct `variant wraps E` edge applies automatically on `try`, `return`, or `=>`. Transitive chains (`Outer wraps Mid`, `Mid wraps Inner`) are rejected (`E0305`). Duplicate `wraps` for one type or more than one `wraps` on a generic type parameter is rejected (`E0304`).

## Borrowed error payloads and `Result<linear T, E>`

- **Borrowed payloads:** When `T` or `E` carries borrows (`ref struct`, `&U`, `StringView`), `Result<T, E>` carries the merged loans of its payload(s) and obeys `ref struct` storage restrictions (`E0207`). Inspecting `&Result<T, E>` reads payload borrows without consuming the caller's `E0301` obligation.
- **`Result<linear T, E>` consuming method allowlist:** In `std::result`, only the fail-closed allowlist of consuming methods that never silently drop `T` accepts a `linear T` payload (while preserving `ref T` / `ref E`):
  - **Admit `linear T`:** `Result.ok`, `Result.unwrap_or_else`, `Result.expect`, `Result.map_err`, `Result.or_err`, `Result.map`, `Result.and_then`, `Result.or_else`.
  - **Stay non-linear (`E0126`):** `Result.is_ok`, `Result.is_err`, `Result.err`, `Result.unwrap_or` (and any bounded/future methods).

## Fallible functions

```agni run expect-exit=42
module errors::basics;

enum ReadError {
    invalid,
    too_large { limit: i32 },
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn answer(): i32 fails ReadError {
    let value = try read_value(true);
    return ok(value + 2);
}

fn main(): i32 {
    return match answer() {
        ok(value) => value,
        err(error) => 1,
    };
}
```

- `T fails E` is the result type: success `T` or error `E`. `E` is usually an enum. `void fails E` is a
  fallible function with no success value.
- A fallible body returns `ok(value)` (`ok()` for `void`) or `err(error)`; a plain `return value;` is a type
  error (`E0102`, "expected Result<i32,...>").
- `try expr` yields the success value, or returns the error from the current function at once (running its
  deferred calls and cleanup first). The enclosing function must fail with the same error type (or wrap it
  via `wraps`): `try` on a `Result` in a function that cannot fail — or returns only an optional `U?` — is
  `E0302`. In a callable returning an optional `U?`, `try opt` propagates a genuine optional `T?` as an
  ordinary `return null;` (keeping normal `E0208` linear obligations); crossing families (`T?` in `U fails E`
  or `U? fails E`) is rejected (`E0302`) — convert explicitly with `ok_or(...)` or `?? return ok(null)`.
- `match` with `ok(name)` and `err(name)` arms handles both sides.

## Results must be handled

Ignoring a result is an error, not a warning. A result left unhandled at scope exit (or overwritten) is
`E0301`:

```agni expect-error=E0301
module errors::unhandled;

enum ReadError {
    invalid,
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn main(): i32 {
    let result = read_value(true);
    return 0;
}
```

To drop a result on purpose, say so with `discard result;`. Overwriting a `var` that holds an unhandled
`Result` before handling or discarding it is also `E0301`:

```agni expect-error=E0301
module errors::overwrite_unhandled;

enum ReadError { invalid }

fn read_value(): i32 fails ReadError => ok(1);

fn main() {
    var result = read_value();
    result = read_value();
    discard result;
}
```

```agni run expect-exit=0
module errors::discarded;

enum ReadError {
    invalid,
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn main(): i32 {
    let result = read_value(false);
    discard result;
    return 0;
}
```

### Borrowing a result

A function can inspect a result through `&Result<T, E>`. Matching through
that parameter leaves the caller responsible for handling its own result.
Here the caller explicitly discards the original after reading it.

```agni run expect-exit=42
module errors::inspect;

enum Failure { absent, }

fn read(r: &Result<i32, Failure>): i32 {
    return match r { ok(n) => *n, err(_) => 0, };
}

fn main(): i32 {
    let r: Result<i32, Failure> = ok(42);
    let value = read(&r);
    discard r;
    return value;
}
```

Returning after the call with the result still unhandled gives `E0301`.

```agni expect-error=E0301
module errors::inspect_unhandled;

enum Failure { absent, }

fn read(r: &Result<i32, Failure>): i32 {
    return match r { ok(n) => *n, err(_) => 0, };
}

fn main(): i32 {
    let r: Result<i32, Failure> = ok(42);
    return read(&r);
}
```

## `try` needs a fallible caller

```agni expect-error=E0302
module errors::try_outside;

enum ReadError {
    invalid,
}

fn read_value(): i32 fails ReadError {
    return ok(1);
}

fn main(): i32 {
    return try read_value();
}
```

## Mapping errors

There is no implicit conversion between error types. Map one explicitly by matching and returning
`err(...)` of the outer type:

```agni run expect-exit=2
module errors::mapping;

enum ParseError {
    empty,
}

enum LoadError {
    bad_input,
}

fn parse(text_length: i32): i32 fails ParseError {
    if (text_length == 0) {
        return err(.empty);
    }
    return ok(text_length);
}

fn load(text_length: i32): i32 fails LoadError {
    return match parse(text_length) {
        ok(value) => ok(value),
        err(error) => err(.bad_input),
    };
}

fn main(): i32 {
    return match load(0) {
        ok(value) => value,
        err(error) => 2,
    };
}
```

## Wrapping errors

An error enum can declare `name wraps E`: a variant with one field `cause: E`. Inside a function that
`fails` that enum, `try`, `return` and an `=>` body wrap any `Result<_, E>` into it, so no mapping
code is needed. `match` binds the original error as `.io { cause }`:

```agni run expect-exit=7
module errors::wrapping;

enum IoError {
    eof,
}

enum ParseError {
    bad { at: i32 },
}

enum LoadError {
    not_found,
    io wraps IoError,
    parse wraps ParseError,
}

fn read(n: i32): i32 fails IoError {
    if (n < 0) {
        return err(.eof);
    }
    return ok(n);
}

fn parse(n: i32): i32 fails ParseError {
    if (n > 100) {
        return err(.bad { at: n });
    }
    return ok(n);
}

fn load(n: i32): i32 fails LoadError {
    let value = try read(n);
    return parse(value);
}

fn main(): i32 {
    return match load(107) {
        ok(value) => value,
        err(error) => match error {
            .not_found => 1,
            .io { cause } => 2,
            .parse { cause } => match cause {
                .bad { at } => at - 100,
            },
        },
    };
}
```

Wrapping is one step: if `LoadError` wraps `Inner` and `Inner` wraps `IoError`, a `fails LoadError`
function cannot `try` an `IoError` (`E0305`; map it explicitly). The wrapped type is an exact nominal
type: optionals, references and results cannot be wrapped (`E0305`), and two variants cannot wrap the
same type (`E0304`). A generic enum may wrap one of its type parameters only in its sole `wraps`
variant (`E0304`), so no instance can wrap one type twice. An explicit `err(...)` never wraps.

```agni expect-error=E0304
module errors::wrap_twice;

enum IoError {
    eof,
}

enum LoadError {
    first wraps IoError,
    second wraps IoError,
}

fn main() {}
```

### Choosing a different error

Use `wraps` to preserve a cause automatically. When the destination error
has a different meaning, match the result and construct the error you want
to return. Here an absent input becomes an application error.

```agni run expect-exit=42
module errors::translate;

enum Input { missing, }
enum Output { absent, }

fn read(): i32 fails Input { return err(.missing); }

fn load(): i32 fails Output {
    match read() {
        ok(n) => { return ok(n); },
        err(e) => { return err(.absent); },
    }
}

fn main(): i32 {
    return match load() { ok(n) => n, err(e) => 42, };
}
```

For one-step conversions without a `wraps` variant, import `std::result` and `std::option`:

- `Result.map_err(f)` / `Result.or_err(e2)` translate the `err` case; `Result.map(f)`, `Result.and_then(f)`, `Result.or_else(f)`, and `Result.ok()` transform `ok` values and recover from errors.
- `Option.ok_or(e)` / `Option.ok_or_else(f)` turn `null` into `err(...)` so `try` propagates it cleanly.

```agni run expect-exit=42
module errors::combinators;

import std::option;
import std::result;

enum Input { missing, }
enum Output { absent, }

fn read(): i32 fails Input { return err(.missing); }
fn parse_opt(): i32? { return null; }

fn load(): i32 fails Output {
    let a = read().map_err(fn(_e: Input): Output => .absent);
    let b = parse_opt().ok_or_else(fn(): Output => .absent);
    match (move a) {
        ok(v) => { discard move b; return ok(v); }
        err(_) => { return move b; }
    }
}

fn main(): i32 {
    return match load() { ok(n) => n, err(_) => 42, };
}
```

### C handles and std errors

A C wrapper can declare its own enum and wrap the standard errors it needs
to propagate. For example, `alloc wraps AllocError` lets `try` propagate
allocation failures. Import `std::option` to turn a null handle into a
separate error with `ok_or`. The `try new` expression reports `AllocError`
when allocation fails.

```agni run expect-exit=0
module errors::ffi;

import std::collection::ArrayList;
import std::memory::AllocError;
import std::option;

struct Device {
    handle: u32*;
}

enum DeviceError {
    no_device,
    alloc wraps AllocError,
}

fn find_device(slot: u32*, present: bool): u32*? {
    if (present) {
        return slot;
    }
    return null;
}

fn open(present: bool): usize fails DeviceError {
    var names = ArrayList<u8>::new();
    try names.try_reserve(64); // AllocError -> DeviceError.alloc
    var slot: u32 = 0;
    let handle = try find_device(&raw mut slot, present).ok_or(DeviceError::no_device);
    let device = try new Device { handle: handle }; // out of memory -> DeviceError.alloc
    return ok(names.capacity());
}

fn main(): i32 {
    return match open(false) {
        ok(n) => 1,
        err(e) => match e {
            .no_device => 0,
            .alloc { cause } => 2,
        },
    };
}
```

Deferred calls and destructors cannot fail: deferring a fallible call is `E0303`. `T fails E` is the same type as
`Result<T, E>`, the spelling to use inside other types: `Result<i32, ReadError>?` is an optional result, and
`fn read(): Result<i32, ReadError>? fails ReadError` nests one result in another. Each layer carries its own
must-handle rule.

## Why this design

- **`fails E` + `try` instead of exceptions.** Exceptions hide exit paths from signatures, complicate
  control flow, and require stack-unwinding tables. `fails E` makes failure modes explicit in the type
  system with zero hidden allocations or unwinding overhead, and works identically in freestanding or
  C-ABI-constrained code.
- **Success-first signatures (`T fails E`).** Spelling the return type `i32 fails ReadError` puts the
  primary return value first while still compiling to the exact nominal `Result<i32, ReadError>` type.
- **Hard compile error on unhandled results (`E0301`).** Rust's `#[must_use]` only warns by default; Agni
  makes dropping or overwriting an unhandled `Result` a compile error (`E0301`) so errors cannot be
  ignored silently.
- **One-step `wraps` instead of transitive `From` chains (`E0305`).** Limiting `wraps` to a single direct
  hop keeps error translations local and predictable without hidden multi-step conversions.

### Which failure mode?

| Situation | Use | Why |
|---|---|---|
| Value may simply be absent (`find`, `lookup`) | `T?` | Lightweight absence; no error payload needed |
| Caller can recover or report failure (`I/O`, `parse`, `alloc`) | `T fails E` | Explicit typed error; enforced handling (`E0301`) |
| Logic invariant broken / out-of-bounds / overflow | `assert` / panic | Program bug; stops immediately with `P000N` trace |

## Coming from C, C++, and Rust

| Concept | C | C++ | Rust | Agni |
|---|---|---|---|---|
| Error return | `int` code + `errno` / out-param | `throw` / `std::expected<T, E>` | `Result<T, E>` | `T fails E` (same type as `Result<T, E>`) |
| Success / failure | `0` / `-1` | `return v;` / `std::unexpected` | `Ok(v)` / `Err(e)` | `ok(v)` / `err(e)` (`ok()` for `void`) |
| Propagation | `if (rc < 0) return rc;` | Stack unwinding / `co_await` | `expr?` | `try expr` |
| Automatic wrapping | Manual | Implicit conversion / catch-rethrow | `impl From<Inner> for Outer` | `variant wraps Inner` (1 step; `E0305` on chain) |
| Ignored error | Allowed | Ignored return or uncaught crash | Warning (`#[must_use]`) | Compile error `E0301` (`discard r;` to drop) |
| Cleanup on error | `goto cleanup;` | RAII destructors on unwind | `Drop` on `?` return | `defer` + `drop fn` (`try` in `defer` is `E0303`) |

## Watch-outs

- **`return r;` and `=> r` auto-wrap one step too.** Inside `fn outer(): i32 fails LoadError`, if
  `LoadError` declares `io wraps IoError` and `read()` returns `Result<i32, IoError>`, then `return read();`
  (or `=> read();`) automatically wraps `IoError` into `LoadError.io` just like `return ok(try read());`.
- **Borrowing a `Result` does not satisfy `E0301`.** Inspecting `&r` in a helper leaves the owner
  responsible for matching or `discard`ing `r` before scope exit or function return (`E0301`).
- **Omitting a `Result` payload field in a `match` pattern is `E0301`.** Even inside an enum or struct,
  every `Result` field must be bound and handled or explicitly `discard`ed.
- **`try` inside `defer` is rejected (`E0303`).** Cleanup calls (`defer call(...);`) must always complete
  without early returns, so `try` cannot appear inside a deferred expression (and an unhandled fallible
  call in `defer` fails `E0301`):

```agni expect-error=E0303
module errors::defer_try;

enum E { fail }
fn step(): i32 fails E => err(.fail);

fn run(): void fails E {
    defer discard try step();
    return ok();
}

fn main() {}
```

- **Typed error payloads discarded via `err(_)` trigger `--lint` (`W0928`).** When matching a `Result`
  whose error enum carries information, `agni check FILE.agni --lint` flags `err(_)` unless an intentionality
  comment explains why the error details are ignored.

## Diagnostic codes

| Code | Meaning |
|---|---|
| `E0301` | Unhandled `Result<T, E>` dropped, overwritten, ignored in `match` pattern, or left live after `&Result` borrow |
| `E0302` | `try` used outside a fallible function with a matching (or one-step `wraps`) error type |
| `E0303` | `try` used inside a `defer` body (bare fallible calls in `defer` must be handled or `discard`ed) |
| `E0304` | Duplicate `wraps` variant for the same type, or a type-parameter `wraps` that is not the sole `wraps` variant |
| `E0305` | Invalid `wraps` target (optional, reference, or `Result`) or multi-step transitive `wraps` chain |
| `E0126` | `linear T` passed to a non-linear `Result` method (outside the consuming allowlist above) |
| `W0928` | Lint: typed error payload discarded via `err(_)` without an explanatory comment |
