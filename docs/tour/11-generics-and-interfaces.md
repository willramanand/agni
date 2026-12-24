# 11. Generics and Interfaces

Once you've written `max_i32`, `max_f64`, and `max_u64`, copying the same logic for every type gets
old fast. **Generics** let you write a function or struct once and reuse it safely for many types.
**Interfaces** let you specify exactly what capabilities a type must have.

## Generic structs and functions (`<T>`)

Type parameters go inside angle brackets `<T>`. The compiler generates fast, specialized code for
each concrete type you use — zero runtime boxing or guesswork.

```agni run expect-output
module tour::generics_basics;

import std::io;

struct Pair<T> {
    first: T;
    second: T;
}

fn Pair::make(first: T, second: T): Pair<T> {
    return { first: move first, second: move second };
}

fn Pair.left(): &T => &self.first;

fn pick_first<T: Copy>(a: T, b: T): T {
    discard b;
    return a;
}

fn main() fails io::IoError {
    let nums = Pair<i32>::make(10, 20);
    let letters = Pair<char>::make('A', 'Z');
    try io::println($"num={*nums.left()} pick={pick_first(42, 7)} letter={*letters.left()}");
    return ok();
}
```

```output
num=10 pick=42 letter=A
```

Notice that inside `fn Pair.left()`, the type parameter `T` from `struct Pair<T>` is already in
scope — you don't repeat `<T>` on the method name.

## Interfaces and conformances

An **`interface`** is a named contract: a list of methods a type promises to provide.

- Declare conformance right on a struct or enum head: `struct Hero: Show { ... }`.
- For built-in or foreign types (like `i32`), add conformance with `i32 impl Show;` inside the
  interface's module.
- Bound a generic type parameter with `T: Show` (or multiple bounds with `T: Show + Copy`).

```agni run expect-output
module tour::interfaces_demo;

import std::io;

interface Show {
    fn tag(): i32;
}

struct Coin: Show {
    value: i32;
}

fn Coin.tag(): i32 => self.value;

struct Gem: Show {
    grade: i32;
}

fn Gem.tag(): i32 => self.grade * 10;

i32 impl Show;
fn i32.tag(): i32 => *self;

fn print_tag<T: Show>(item: &T) fails io::IoError {
    try io::println($"tag={item.tag()}");
    return ok();
}

fn main() fails io::IoError {
    let c = Coin { value: 5 };
    let g = Gem { grade: 4 };
    let n: i32 = 9;
    try print_tag(&c);
    try print_tag(&g);
    try print_tag(&n);
    return ok();
}
```

```output
tag=5
tag=40
tag=9
```

For real-world text formatting, Agni's standard library provides **`std::fmt::Describe`** (for
`$"..."` holes) and **`std::fmt::Display`** (for streaming into a `Formatter`).

## Closures and functions as values: `fn(A): R`

Sometimes you want to pass *behavior* as an argument — for instance, a transform to apply to every
number or a filter condition. Agni uses **`fn(x: i32): i32 => expr`** for inline anonymous
functions (closures), and `fn(A): R` for function types.

A closure can capture local variables automatically (by borrow), or take ownership explicitly with
**`[move x]`** when it needs to outlive the current function:

```agni run expect-output
module tour::closures_demo;

import std::io;

fn apply<F: Fn(i32): i32>(f: F, value: i32): i32 {
    return f(value);
}

fn make_adder(base: i32): own Fn(i32): i32 {
    return new fn [move base](x: i32): i32 => base + x;
}

fn main() fails io::IoError {
    let scale = 3;
    let mul = fn(v: i32): i32 => v * scale;
    let add_ten = make_adder(10);

    try io::println($"apply={apply(mul, 14)} add_ten={add_ten(32)}");
    return ok();
}
```

```output
apply=42 add_ten=42
```

Notice the difference:
- `Fn(i32): i32` — callable interface (can capture variables, works with generics and `&Fn(...)`).
- `fn(i32): i32` — plain non-capturing function pointer type.

## Key takeaways

- Use `<T>` on structs and functions to avoid duplicating logic across types.
- Define contracts with `interface`; conform with `struct S: I` (or `T impl I;` for foreign types).
- Bound generics with `T: Show` (combine multiple bounds with `+`).
- Write closures as `fn(x: i32): i32 => x + 1`; use `[move x]` when transferring ownership into a
  closure that outlives the caller.

## Try it

1. Add a `fn describe(): StringView` requirement to `interface Show` and implement it for two structs.
2. Write `fn apply_twice<F: Fn(i32): i32>(f: F, x: i32): i32` returning `f(f(x))`.
3. Create a heap-owned closure `make_multiplier(factor: i32): own Fn(i32): i32` using `[move factor]`.

## Go deeper

- [Manual Ch. 4: Generics and interfaces](../manual/04-structs-methods.md)
- [Manual Ch. 18: Functions as values and closures](../manual/18-closures.md)
- [Manual Ch. 29: `std::fmt::Describe` and `std::fmt::Display`](../manual/29-formatting.md)
