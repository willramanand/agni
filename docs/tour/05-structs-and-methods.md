# 5. Structs and Methods

Single numbers and booleans quickly stop being enough. To describe a player, a rectangle, or a
config, you want to bundle related data under one meaningful name.

In Agni, a **`struct`** is a plain, lightweight bundle of named fields — no hidden object header, no
inheritance chain, and no surprise runtime overhead.

## Defining structs and creating values

Every field ends with `;` and must have a type. Agni supports two ways to construct a struct:

- **Named literal** (`Point { x: 3, y: 4 }`) — works anywhere, even when no type is written yet.
- **Contextual literal** (`{ x: 3, y: 4 }`) — shorter whenever the compiler already knows the type
  (from a variable annotation, parameter, return type, or enclosing field).

```agni run expect-output
module tour::structs_basics;

import std::io;

struct Point {
    x: i32;
    y: i32;
}

struct Rect {
    origin: Point;
    width: i32;
    height: i32;
}

fn make_rect(w: i32, h: i32): Rect {
    // Contextual `{ .. }` literal: the return type tells Agni this is a `Rect`.
    return { origin: { x: 0, y: 0 }, width: w, height: h };
}

fn main() fails io::IoError {
    let p = Point { x: 3, y: 4 };
    var r = make_rect(10, 5);
    r.origin = p;
    try io::println($"({r.origin.x}, {r.origin.y}) {r.width}x{r.height}");
    return ok();
}
```

```output
(3, 4) 10x5
```

Because every field of `Point` is a plain copyable number, `r.origin = p;` simply copies `p`'s bytes.

Notice also **field shorthand**: when a local variable has the same name as a field, you can write
`Point { x, y }` instead of `Point { x: x, y: y }`.

## Field defaults and copy-update (`..base`)

Fields can declare constant defaults so callers only specify what they want to change:

```agni run expect-output
module tour::struct_defaults;

import std::io;

struct Config {
    port: u16 = 8080;
    retries: u32 = 3;
    timeout_ms: u32 = 5000;
}

fn main() fails io::IoError {
    let dev = Config {};
    let prod = Config { port: 443, timeout_ms: 2000, ..dev };
    try io::println($"dev={dev.port} retries={dev.retries} timeout={dev.timeout_ms}");
    try io::println($"prod={prod.port} retries={prod.retries} timeout={prod.timeout_ms}");
    return ok();
}
```

```output
dev=8080 retries=3 timeout=5000
prod=443 retries=3 timeout=2000
```

Leaving out a required field (one with no default) is caught at compile time (`E0103`):

```agni expect-error=E0103
module tour::struct_missing;

struct Size {
    width: i32;
    height: i32;
}

fn main(): i32 {
    let s: Size = { width: 10 };
    return s.width;
}
```

## Methods and associated functions

In Agni, methods live at module scope and attach to a type using its name. This keeps data layout
(`struct`) clean and separate from behavior (`fn`).

There are four forms:

| Syntax | What it receives | How you call it |
|---|---|---|
| `fn Type::new(...)` | Nothing (factory / helper) | `Type::new(...)` (or `.new(...)` when type is known) |
| `fn Type.m(...)` | Shared borrow (`self: &Type`) — read-only | `val.m(...)` |
| `mut fn Type.m(...)` | Exclusive borrow (`self: &mut Type`) — can edit | `val.m(...)` (needs `var val`) |
| `move fn Type.m(...)` | Owned value (`self: Type`) — consumes `val` | `val.m(...)` |

Inside an instance method, `self` is automatically available without having to write it in the
parameter list!

```agni run expect-output
module tour::methods;

import std::io;

struct Counter {
    value: i32;
    step: i32;
}

// Associated function (no `self`) — Agni's idiom for constructors.
fn Counter::new(step: i32 = 1): Counter {
    return { value: 0, step: step };
}

// Read-only method (`self` is `&Counter`).
fn Counter.current(): i32 => self.value;

// Mutating method (`self` is `&mut Counter`).
mut fn Counter.tick() {
    self.value += self.step;
}

// Consuming method (`self` is `Counter`).
move fn Counter.finish(): i32 => self.value;

fn main() fails io::IoError {
    var c = Counter::new(5);
    c.tick();
    c.tick();
    try io::println($"before finish: {c.current()}");
    let final_value = c.finish();
    try io::println($"after finish: {final_value}");
    return ok();
}
```

```output
before finish: 10
after finish: 10
```

Calling a `mut fn` on an immutable `let` binding fails to compile — Agni guarantees read-only values
stay read-only.

## Key takeaways

- A `struct` groups named fields with zero hidden overhead.
- Use `Type { field: val }` anywhere, or contextual `{ field: val }` when the target type is known.
- Give fields constant defaults (`retries: u32 = 3;`), and derive variants of `Copy` structs with `..base`.
- Write `fn Type::new(...)` for factories (called with `::`), and `fn` / `mut fn` / `move fn Type.m(...)`
  for methods (called with `.`).
- Inside `fn` / `mut fn` / `move fn`, `self` is implicit.

## Try it

1. Define a `struct Circle { radius: f64; }` with `fn Circle::unit(): Circle` and `fn Circle.area(): f64`.
2. Add `mut fn Circle.scale(factor: f64)` and verify it works on `var` but is rejected on `let`.
3. Create a `Config` struct with two defaulted fields and build a customized copy with `..base`.

## Go deeper

- [Manual Ch. 4: Structs and methods](../manual/04-structs-methods.md)
- [Manual Ch. 16: Operators on your own types (`std::ops`)](../manual/16-operators.md)
