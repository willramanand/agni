# Agni for agents and programmers familiar with Rust, C or Zig

Use this guide to translate familiar constructs into Agni. The `agents-doctest` suite
checks the examples with the manual test runner. See the [specification](../Agni_Language_Spec.md)
for language rules, the [manual](../manual/README.md) for worked examples and the
[standard library index](../std-index.md) for public API names.

## Choose a command

The installed `agni` executable (`agni.exe` on Windows) handles files and packages.
Use `agni check FILE.agni` for a standalone file, even inside a package. To check a
package and its dependencies, run `agni check` in the directory containing `agni.toml`.
See [Choose a command](../manual/02-toolchain.md#choose-a-command) for routing and help.

- Check support with `agni capabilities --format json`. Read each feature’s status and limits.
- For automation, use an explicit command such as `agni check --format json` and inspect
  its exit status. A package report includes `compiler_report_json` for compiler details.
- For a source excerpt without color, use `agni check --diagnostic-style=rich --color=never`.
  Look up a code with `agni explain E0205`.
- Offline read-only agent query and onboarding commands:
  - `agni context` — inspect active workspace/member, effective language mode, target, and dependencies.
  - `agni guide [TOPIC]` and `agni examples [TOPIC]` — compact syntax/idioms and verified runnable examples.
  - `agni search "terms"` and `agni api SYMBOL` — search and inspect exact public signatures, ownership, errors, and contracts.
  - `agni explain CODE --format json` — machine-readable rule with linked guide and example IDs.
  - `agni guide --template agents` / `agni new --agents DIR` — opt-in project `AGENTS.md` template.
- In an interactive terminal, `agni` or `agni ui` opens the
  [menu](../manual/02-toolchain.md#terminal-menu). Select a row with the arrow keys or
  mouse wheel. Press `?` or click Guide for help, then Esc or Back to return.

## Translation table

| You would write (Rust / C / Zig) | Agni writes | Where |
|---|---|---|
| `fn f(x: i32) -> i32` | `fn f(x: i32): i32` | spec 4 |
| `let mut x = 1;` | `var x = 1;` (`let` never reassigns) | spec 4, manual 01 |
| last expression as the result | `return value;` always (or an `=> expr` body) | spec 4 |
| `impl I for T { fn m(..) }` | `struct T: I { .. }` + module-scope `fn T.m(..)` / `mut fn T.m(..)` / `move fn T.m(..)` | spec 11, manual 04 |
| `impl T { fn new() }` | `fn T::new(): T` or `fn T::create(): T`, called `T::create()` | spec 4 |
| `T::create()` / `Enum::A` | Mode 2026 (default): `T::create()`, `Enum::a` (`.` for instance fields/methods; legacy mode uses `.` for type members) | spec 4, migration |
| `unsafe impl Send for T` | `struct T: unsafe I` (only for an `unsafe interface`; backed/C enums keep `impl unsafe I`) | spec 11, manual 14 |
| `impl I for u32` (foreign type) | statement `u32 impl I;` in the interface's module | spec 11 |
| `Result<T, E>` + `?` | `fn f(): T fails E` + prefix `try f()`; `return ok(v);` / `err(e)` | spec 8, manual 09 |
| `From<E>` error conversion | error enum variant `io wraps IoError` | spec 8 |
| `fn f<'a>(a: &'a T, b: &T) -> &'a U` | `fn f(a: &T, b: &T): &U from a` (`from a, b` for both) | spec 6, manual 06 |
| struct holding `&'a T` | `ref struct S { r: &T; }` | spec 6, manual 06 |
| `Box<T>` / `Box::new(v)` | `own T` / `new T { .. }` | manual 05 |
| `drop(x)` implicit / `Drop` | `move x` for consuming calls, optional for a legal return transfer. Destructor `drop fn T(self: &mut T) { }` | manual 05, 07 |
| `\|x\| x + 1`, `move \|\| ..` | `fn(x: i32): i32 => x + 1`, `fn [move x]() { .. }` | spec 11, manual 18 |
| `impl Fn(i32) -> i32`, `&dyn Fn` | bound `F: Fn(i32): i32`, reference `&Fn(i32): i32` | manual 18 |
| `Box<dyn FnMut()>` | `own FnMut()` made with `new fn [move x]() { .. }` | manual 18 |
| `fn(i32) -> bool` pointer | `fn(i32): bool` | manual 18 |
| C varargs / `&[T]` arg packs | `params values: Slice<i32>` (last parameter) | spec 4, manual 11 |
| `Vec<T>` | `std::collection::ArrayList<T>` (`ArrayList<i32>::new()`, `push`, `try_push`, `pop(): T?`) | manual 19 |
| `&str` / `String` | `StringView` / `std::string::String` (`String::from("a")`); naming the type needs `import std::string::StringView;` | manual 03 |
| `impl<T> S<T> { fn get(&self) }` | `fn S.get()`: methods of `S<T>` already have `T` and its bounds (`fn S.get<T>` is E0101); call statics as `S<u32>::make(x)` | spec 11 |
| `fn f(mut self)` | `move fn T.f()` (implicit `Self`) or `fn T.f(var self: T)` when mutating by-value `self` | spec 4 |
| `&[T]` / `&mut [T]` | `Slice<T>` / `SliceMut<T>`; `&arr`, `arr[a..b]` | manual 11 |
| `[T; N]` | `T[N]`, literal `[0; 8]` | manual 11 |
| Zig `Allocator`, arena | `std::memory::AllocRef`, `std::memory::arena::Arena` | manual 14, 19 |
| `T: Trait + Other` | `T: Trait + Other` (same) | manual 04 |
| `T::new()` in a generic body | `T::make(v)` (receiver-less requirement `fn Self::make(...)` in `T`'s bound) | spec 11 |
| `Option<T>`, `Some(x)`, `None` | `T?`, plain `x`, `null`; `v ?? d`, `if let x = v { }` | manual 08 |
| `match e { E::A => .. }` | `match e { .a => .., .b { x } => .., }` | manual 08 |
| `defer` (Zig) / RAII | `defer call();` (no `errdefer`: `drop`, flag + `defer`, or `linear` guard) | manual 07 |
| `unsafe { *p }`, `*mut T` / `*const T` | `unsafe { *p }`, `T*` / `const T*`, `&raw mut x` | manual 14 |
| `extern "C" fn` / `#[link_name]` | `extern C fn f(x: c_int): c_int;` + `@link::name("sym")` | manual 17 |
| `#[inline]`, `#[repr(C)]` | keyword `inline`, `c struct`; directives `@target::..`, `@link::..`, `@build::..` | spec 13 |
| `println!("..")` | no macros; `var out = io::stdout(); try io::write_all(&mut out, "hi\n".bytes());` (`import std::io`), `process::exit(n)` | manual 20 |
| `for x in xs` | `for (x in xs)` borrows each element of an `ArrayList`. Use `*x` to read the value. | manual 01, 11 |

## Functions, `var`, explicit `return`

```agni run expect-exit=42
module agents::basics;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn double(x: i32): i32 => x * 2;

fn main(): i32 {
    var total = 0;
    for (var i: i32 = 0; i < 3; i += 1) {
        total += i;
    }
    return add(double(total), 36);
}
```

A body ending in a bare expression is a syntax error with a note (no implicit tail return):

```agni expect-error=E0003
module agents::tail;

fn add(a: i32, b: i32): i32 {
    a + b
}

fn main() {}
```

## Structs, methods, interfaces

Methods are module-scope `fn Type.name`; conformance is declared on the type head.

```agni run expect-exit=42
module agents::interfaces;

interface Shape {
    fn area(): i32;
}

interface Maker {
    fn Self::make(v: i32): Self;
}

struct Square: Shape, Maker {
    side: i32;
}

fn Square.area(): i32 {
    return self.side * self.side;
}

fn Square::make(v: i32): Square {
    return { side: v };
}

fn total<T: Shape>(item: &T): i32 {
    return item.area();
}

fn build<T: Maker>(v: i32): T {
    return T::make(v);
}

fn main(): i32 {
    let s: Square = build(6);
    return total(&s) + 6;
}
```

```agni expect-error=E0003
module agents::impl_block;

interface Shape {
    fn area(self: &Self): i32;
}

struct Square {
    side: i32;
}

impl Shape for Square {
}

fn main() {}
```

An `unsafe interface` (like `std::memory::Allocator`) is implemented with `: unsafe` (`struct Three: unsafe Narrow`, or `impl unsafe` on backed/C enums); a plain conformance without `unsafe` is
`E0422`, and Rust's `impl I for T` / `unsafe impl I for T` block is a parse error (`E0003`) with a note.

```agni run expect-exit=3
module agents::unsafe_interface;

/// `width` is at most 4.
unsafe interface Narrow {
    fn width(): usize;
}

/// Unsafe impl: always 3.
struct Three: unsafe Narrow {}

fn Three.width(): usize {
    return 3;
}

fn main(): i32 {
    let t = Three {};
    return t.width() as i32;
}
```

## Errors: `fails` + `try`

```agni run expect-exit=42
module agents::errors;

enum ParseError {
    empty,
}

enum LoadError {
    missing,
    parse wraps ParseError,
}

fn parse(n: i32): i32 fails ParseError {
    if (n == 0) {
        return err(.empty);
    }
    return ok(n * 2);
}

fn load(n: i32): i32 fails LoadError {
    let v = try parse(n); // ParseError -> LoadError.parse
    return ok(v + 2);
}

fn main(): i32 {
    return match load(20) {
        ok(v) => v,
        err(e) => 1,
    };
}
```

Postfix `?` is a syntax error with a note naming `try`:

```agni expect-error=E0003
module agents::question;

enum E {
    bad,
}

fn f(): i32 fails E {
    return ok(1);
}

fn g(): i32 fails E {
    let x = f()?;
    return ok(x);
}

fn main() {}
```

## Ownership: `own`, `new`, `move`

```agni run expect-exit=42
module agents::ownership;

struct Counter {
    value: i32;
}

fn consume(c: own Counter): i32 {
    return c.value;
}

fn main(): i32 {
    let c = new Counter { value: 42 };
    let moved = move c;
    return consume(move moved);
}
```

## Borrows: `from` instead of lifetimes, `ref struct`

```agni run expect-exit=42
module agents::borrows;

struct Item {
    cost: i32;
}

fn pricier(a: &Item, b: &Item): &Item from a, b {
    if (a.cost > b.cost) {
        return a;
    }
    return b;
}

ref struct Cursor {
    items: Slice<i32>;
    pos: usize;
}

mut fn Cursor.next(): i32 {
    let v = self.items[self.pos];
    self.pos += 1;
    return v;
}

fn main(): i32 {
    let a = Item { cost: 30 };
    let b = Item { cost: 10 };
    let data: i32[2] = [1, 1];
    var cursor = Cursor { items: &data, pos: 0 };
    return pricier(&a, &b).cost + cursor.next() + cursor.next() + 10;
}
```

## Closures

```agni run expect-exit=42
module agents::closures;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn run(f: &Fn(i32): i32): i32 {
    return f(1);
}

fn make(base: i32): own Fn(i32): i32 {
    return new fn [move base](k: i32): i32 => base + k;
}

fn main(): i32 {
    let offset = 10;
    let add = fn(v: i32): i32 => v + offset;
    let boxed = make(20);
    return apply(add, 1) + run(&add) + boxed(0);
}
```

## Generic types and bounds

```agni run expect-exit=42
module agents::generic_types;

interface Source {
    type Item;
    mut fn next(): Self::Item?;
}

struct Counter<T: Copy>: Source {
    value: T;
    left: u32;
}

type Counter::Item = T;

fn Counter::start(value: T, left: u32): Counter<T> {
    return { value: value, left: left };
}

mut fn Counter.next(): T? {
    if (self.left == 0) {
        return null;
    }
    self.left -= 1;
    return self.value;
}

fn total<S: Source, F: Fn(&S::Item): i32>(var s: S, weigh: F): i32 {
    var sum = 0;
    while (true) {
        if let item = s.next() {
            sum += weigh(&item);
        } else {
            break;
        }
    }
    return sum;
}

fn main(): i32 {
    let c = Counter<i32>::start(6, 7);
    return total(c, fn(x: &i32): i32 => *x);
}
```

## Collections, text, views, `params`, arenas

```agni run expect-exit=42
module agents::collections;

import std::memory::arena::Arena;
import std::collection;
import std::collection::ArrayList;
import std::memory::AllocRef;
import std::string::String;

struct Point {
    x: i32;
}

fn sum(params values: Slice<i32>): i32 {
    var t = 0;
    for (var i: usize = 0; i < values.len(); i += 1) {
        t += values[i];
    }
    return t;
}

fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(10);
    xs.push(20);
    let last = xs.pop() ?? 0;
    let name = String::from("abc");
    var arena = Arena::new(AllocRef::heap());
    let p = arena.create(Point { x: 6 });
    let row: i32[3] = [1, 2, 3];
    return last + xs[0] + p.x + (name.len() as i32) + sum(&row) - sum(1, 2) - 0 * sum();
}
```

## Optionals, enums, `match`, `defer`

```agni run expect-exit=42
module agents::control;

enum Event {
    quit,
    damage { amount: i32 },
}

struct Log {
    count: i32;
}

mut fn Log.bump() {
    self.count += 1;
}

fn amount(e: Event): i32 {
    return match e {
        .quit => 0,
        .damage { amount } => amount,
    };
}

fn find(ok: bool): i32? {
    if (ok) {
        return 30;
    }
    return null;
}

fn main(): i32 {
    var log = Log { count: 0 };
    {
        defer log.bump();
    }
    var total = amount(Event::damage { amount: 10 }) + log.count;
    if let v = find(true) {
        total += v;
    }
    return total + (find(false) ?? 1);
}
```

## Modules and re-exports

`module a::b;` is the first line of every file and must match its path under the module root. `import a::b;`
binds `b` (use `b::item`); `import a::b::Item;` binds `Item`; `pub import a::b::Item;` re-exports.

```agni file=geo/shapes.agni
module geo::shapes;

pub fn area(w: i32, h: i32): i32 {
    return w * h;
}
```

```agni file=geo.agni
module geo;

pub import geo::shapes::area;
```

```agni run expect-exit=42 file=main.agni
module agents::app;

import geo;
import geo::shapes;

fn main(): i32 {
    return geo::area(5, 8) + shapes::area(1, 2);
}
```

## Unsafe, raw memory, C

```agni run expect-exit=7
module agents::unsafe_c;

@link::name("abs")
extern C fn c_abs(x: c_int): c_int;

fn bump(p: i32*) {
    unsafe {
        *p = *p + 1;
    }
}

fn main(): i32 {
    var x: i32 = 2;
    bump(&raw mut x);
    var r: c_int = 0;
    unsafe {
        r = c_abs(-4);
    }
    return x + r;
}
```

## Common agent mistakes

- Rust spellings: `->`, `let mut`, `impl I for T`, `unsafe impl`, postfix `?`, `'a`, `|x|`,
  `name!()`, `Vec` / `str` / `Box` / `Option`. Each is rejected with a `note:` naming the Agni form
  (manual ch 13). Note that `Type::new()` is valid in default 2026 mode (`Type.new()` is legacy mode).
- Forgetting `move`: passing or assigning a move type (`own T`, a struct with a destructor, `String`,
  `ArrayList`) without `move` is `E0205`; a fresh value (`new T { .. }`) needs none.
- Return an owned binding or field directly when `move` would be legal. For example, `return self.field;`
  works for a movable field of by-value `self`. A returned reference must still satisfy the origin rules.
  Use `return ok(x);` for a built-in result payload and `return consume(move x);` for a consuming call.
- A fallible body returns `ok(v)` / `err(e)`, never a bare `v` (`E0102`); every result is used or
  `discard`ed.
- `match` on optionals is not implemented: use `if let` / `??`.
- Put parentheses around the loop header. See [loops over ranges and views](../manual/11-arrays-views.md#loops-over-ranges-and-views).
- [Deferred calls](../manual/07-cleanup.md#defer) evaluate their receiver and arguments at block exit.
  Registering a call does not borrow the receiver for the rest of the block. Passing an existing
  reference to a deferred call keeps that reference live until exit.
- Use `agni fmt --check FILE.agni` to inspect formatting. On refusal, read the diagnostic
  and preserve the original input. See [source formatting](../manual/02-toolchain.md#agni-fmt).
- Field and method names share one namespace: `fn W.items()` beside field `items` is `E0101`.
- Use [`<ref T>`](../manual/06-borrowing.md#borrowed-type-arguments-ref-t) for type arguments that
  may contain borrows and [`<const N: usize>`](../manual/04-structs-methods.md#generics) for array lengths.
  A [`linear struct`](../manual/07-cleanup.md#linear-types-cleanup-that-must-not-be-skipped) must be consumed on every successful path.
- `Result` helper methods (`.unwrap_or(...)`, `.is_ok()`, `.map(...)`, etc.) require
  `import std::result;` (without it, `match` or `discard` the result); `Option` helpers live in
  `std::option`.
- Integers have no `.compare()` method (write `<` / `>`).
- Suspected compiler or std bug: write a minimal repro (<= 15 lines) first, then a friction-log entry or a
  debt row with it. Document any workaround alongside the reproduction.

## Language mode 2026

`language = "2026"` is the **default** language mode. Packages that still require the prior syntax
opt back in with `language = "legacy"` under `[package]` in `agni.toml` or `--language=legacy` on
CLI commands.
Existing legacy packages migrate with:

- `agni fix --migrate=oo-syntax --dry-run` — preview mechanical rewrites and preserved exceptions.
- `agni fix --migrate=oo-syntax --apply` — apply rewrites across the package and verify under `--language=2026`.
- `agni fmt` — format sources using 2026 syntax rules.
- `agni doc` — generate documentation in 2026 mode.

See the [OO syntax migration guide](../migration/oo-syntax.md) for whole-package scope and details.

When targeting `language = "2026"`, emit these idiomatic forms:

- **Implicit receivers:** `fn` (`&Self`), `mut fn` (`&mut Self`), `move fn` (`Self`); omit `self`
  from the parameter list.
- **Preserved explicit receivers:** keep explicit syntax for `pin self`, field-scoped views
  (`self: &mut World.{...}`), and `drop fn`.
- **Type-level `::` access:** `fn Type::assoc` for associated/static functions, `Type::create(...)`,
  `Enum::variant`, `T::make(...)`. Keep `.` for instance method declarations (`fn/mut fn/move fn Type.name`)
  and instance member access (`p.sum()`).
- **Conformances:** `struct S: I` and `enum E: I` for direct conformances. Keep `impl` for backed
  native enums (`enum Code: u16 impl I`), C enums (`c enum Color: u32 impl I`), conditional
  conformances (`Box<T: Eq> impl Eq;`), and standalone conformances (`u32 impl Hash;`).
- **Interface composition:** `interface Living: Damageable, Healable`.
- **Explicit field delegation:** `struct Player: Living(health)`.
- **Struct field shorthand:** `Point { x, y }`.
- **Contextual calls:** `.create(100)` when the expected type is known.
- **Parameter defaults:** trailing constant defaults only, direct calls only, forbidden on interface
  requirements and concrete implementations of interface requirements, and no named arguments. Function
  values, callbacks, and interface dispatch require full arity.
- **Closures:** prefer explicit `fn(x: i32): i32 => x + 1` in portable code; shorthand closures
  (`x => x.active`) exist in 2026 mode when parameter types are inferred from context, subject to project
  style approval. Keep generic `_` placeholders out of recommendations (preserve ordinary `_` wildcards).

```agni run expect-exit=42
module agents::mode_2026;

interface Damageable { mut fn take_damage(amount: i32); }
interface Healable { mut fn heal(amount: i32); }
interface Living: Damageable, Healable {}

struct Health: Living { value: i32; }
mut fn Health.take_damage(amount: i32) { self.value -= amount; }
mut fn Health.heal(amount: i32) { self.value += amount; }

struct Player: Living(health) { health: Health; }

struct Point { x: i32; y: i32; }
fn Point::create(x: i32, y: i32 = 0): Point => Point { x, y };
fn Point.sum(): i32 => self.x + self.y;
mut fn Point.shift(dx: i32) { self.x += dx; }
move fn Point.take_x(): i32 => self.x;

interface Describe { fn tag(): i32; }
enum Code: u16 impl Describe { ok = 0, }
fn Code.tag(): i32 => self.raw() as i32;
c enum Color: u32 impl Describe { red = 1, }
fn Color.tag(): i32 => self.raw() as i32;

fn main(): i32 {
    var hero = Player { health: Health { value: 10 } };
    hero.take_damage(3);
    hero.heal(5);
    var p: Point = .create(30);
    p.shift(hero.health.value);
    return p.take_x() + Code::ok.tag() + Color::red.tag() - 1;
}
```

## Where to look

| Topic | Spec section | Manual chapter |
|---|---|---|
| syntax, `let` / `var`, methods, imports | 4 | 01, 04, 10 |
| types, numbers, text | 5, 10 | 03 |
| ownership, borrows, `from`, `ref struct` | 6 | 05, 06 |
| control flow, optionals, enums | 7 | 08 |
| errors | 8 | 09 |
| destructors, `defer` | 9 | 07 |
| generics, interfaces, closures, operators | 11 | 04, 16, 18 |
| unsafe, raw memory, allocators | 15 | 14 |
| C interop | 14 | 17 |
| collections | (std) | 19 |

- `agni explain E0205` prints the code's meaning and the manual section; `docs/manual/13-diagnostics.md`
  "Code index" lists every code.
- `docs/std-index.md`: every public std item (module, kind, signature, first doc line), generated by
  `scripts/gen_std_index.py`.
- Check `docs/Agni_Language_Spec.md` and `docs/std-index.md` for language rules and exported stdlib symbols.

## Maintenance notes (AX, D-C250)

- D-C250 (user-overridable): foreign spellings keep their existing code and add one related `note:` (no new
  E-codes); `unsafe impl I for T` moved from E0901 to E0701 (same as `impl I for T`). Notes live in
  `src/syntax/parser_internal.h` (`FailNote`), `src/syntax/parser_cursor.cc`
  (`ForeignTokenNote`, `ValidateIdentifier`), `src/syntax/statements.cc` (tail `;`),
  `src/syntax/expressions.cc` (`|x|`), `src/syntax/declarations.cc` (`unsafe impl`),
  `src/syntax/literals.cc` (`'a` in `ScanCharLiteral`), `src/checker.cpp` (`foreign_type_note`: `Vec`, `str`, `String`
  unimported, `Box`, `Option`). Test: `tests/test_compiler.py` `test_foreign_spelling_notes`.
- This page: ctest `agents-doctest` (`tests/test_manual.py --docs docs/agents`). A language change that breaks a
  block fails there: fix the block in the same commit.
- `docs/std-index.md`: rerun `python scripts/gen_std_index.py` after any `stdlib/` `pub` change (ctest
  `std-index` = `--check`). Interface requirements and compiler-provided functions are not listed yet.
