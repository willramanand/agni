# 4. Functions and Modules

As programs grow, you want to break work into small, reusable pieces with clear names and clean
boundaries. **Functions** split logic inside a file; **modules** and **packages** split code across
files and projects.

## Functions

A function takes typed inputs and declares its return type after `:`. Leaving off the return type
means `void` (returns nothing).

Agni always requires an **explicit `return`** inside `{ ... }` blocks — there is no hidden "last
expression returns automatically" rule. For short one-line functions, you can use `=> expr;`.

```agni run expect-output
module tour::functions;

import std::io;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

// Short expression body using `=>`.
fn double(x: i32): i32 => x * 2;

// Trailing parameter default: callers may omit `bonus`.
fn score(base: i32, bonus: i32 = 10): i32 {
    return base + bonus;
}

fn announce(value: i32) fails io::IoError {
    try io::println($"result = {value}");
    return ok();
}

fn main() fails io::IoError {
    let total = add(double(10), score(12));
    try announce(total);
    try announce(score(12, 5));
    return ok();
}
```

```output
result = 42
result = 17
```

Notice how easy function signatures are to read: every parameter and return type is spelled out, so
you never have to read the whole body just to call a function.

Forgetting `return` in a block body is a syntax error (`E0003`):

```agni expect-error=E0003
module tour::missing_return;

fn add(a: i32, b: i32): i32 {
    a + b
}

fn main(): i32 {
    return add(1, 2);
}
```

## Modules, `import`, and `pub`

Every `.agni` file is a **module** whose `module` name matches its path under the source root:

- `src/main.agni` → `module main;` (or your app's module name)
- `src/math/geom.agni` → `module math::geom;`

Inside a module, **everything is private by default**. To let other files use a function, struct,
constant, or type, mark it `pub`.

Other files bring items in explicitly with `import`:
- `import math::geom;` binds the module name `geom`, so you call `geom::area(3, 4)`.
- `import math::geom::area;` binds `area` directly, so you call `area(3, 4)`.
- `pub import math::geom::area;` re-exports `area` from a facade module.

There are no wildcard `import a::*;` imports in Agni, so you can always tell where every name comes
from.

## Splitting code across files

Here is a real multi-file example. Each `file=` block becomes its own file under one module root:

```agni file=math/geom.agni
module math::geom;

pub fn area(width: i32, height: i32): i32 {
    return width * height;
}

// Private helper: invisible outside `math::geom`.
fn double_it(x: i32): i32 => x * 2;

pub fn perimeter(width: i32, height: i32): i32 {
    return double_it(width + height);
}
```

```agni file=math.agni
module math;

pub import math::geom::area;
```

```agni run expect-output file=main.agni
module tour::modules_demo;

import math;
import math::geom;
import std::io;

fn main() fails io::IoError {
    let a = math::area(6, 7);
    let p = geom::perimeter(6, 7);
    try io::println($"area={a} perimeter={p}");
    return ok();
}
```

```output
area=42 perimeter=26
```

## Packages (`agni.toml`)

When a project grows beyond a couple of files, a **package** groups your source files, build
settings, and dependencies around a single `agni.toml` manifest created by `agni new`:

```toml
[package]
name = "hello"
version = "0.1.0"
language = "2026"
```

Typical layout:

```text
hello/
  agni.toml
  src/
    main.agni
    math/
      geom.agni
```

Inside the package directory:
- `agni check` type-checks the whole package without waiting to link an executable.
- `agni run` compiles and runs `src/main.agni`.
- `agni test` runs your unit tests.
- `agni fmt` formats your source files.

## Key takeaways

- Always write parameter types and return types; omit the return type only for `void`.
- Use explicit `return expr;` inside `{ ... }` blocks, or `=> expr;` for single-expression bodies.
- Trailing parameters may have constant defaults (`bonus: i32 = 10`).
- Every file starts with `module ...;` matching its path. Items are private unless marked `pub`.
- Use explicit `import`s (`import a::b;` or `import a::b::Item;`) — never glob imports.

## Try it

1. Create a package with `agni new calc`.
2. Add `src/ops.agni` with `module ops;` and a `pub fn cube(n: i32): i32`.
3. Import `ops` in `src/main.agni` and print `ops::cube(4)`.

## Go deeper

- [Manual Ch. 10: Modules, `pub` and imports](../manual/10-modules.md)
- [Manual Ch. 2: Using `agni` for files and packages](../manual/02-toolchain.md)
