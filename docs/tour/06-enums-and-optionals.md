# 6. Enums and Optionals

Two of the most common bugs in software are:

1. **Forgetting a case** (handling "pending" and "done", then crashing when "failed" arrives).
2. **Unexpected `null`** (assuming a search found a user when it actually found nothing).

Agni solves both in the type system with **`enum`** and **optionals (`T?`)**.

## Enums: one value, several possible shapes

A struct holds *all* its fields at once ("a point has an `x` AND a `y`").
An `enum` holds *one* variant at a time ("an event is quit, OR click, OR resize").

Variants can be bare names (unit variants) or carry named payload fields in `{ ... }`.

```agni run expect-output
module tour::enums_basics;

import std::io;

enum Direction {
    north,
    south,
    east,
    west,
}

enum Event {
    quit,
    resize { width: i32, height: i32 },
    key { code: char },
}

fn describe(e: Event): i32 {
    return match e {
        .quit => 0,
        .resize { width, height } => width * height,
        .key { code } => code as i32,
    };
}

fn main() fails io::IoError {
    let dir = Direction::north;
    let d_num = match dir {
        .north => 1,
        .south => 2,
        .east => 3,
        .west => 4,
    };
    let e = Event::resize { width: 4, height: 3 };
    try io::println($"dir={d_num} event={describe(e)}");
    return ok();
}
```

```output
dir=1 event=12
```

Notice how clean `match` is:
- Use `Event::resize { ... }` to construct a variant, and `.resize { width, height }` inside `match`
  (or anywhere the compiler already knows the enum type).
- `match` is **exhaustive**: if you forget a variant, the compiler rejects your code (`E0310`) instead
  of letting a surprise value slip through at runtime!

```agni expect-error=E0310
module tour::enums_nonexhaustive;

enum Light {
    red,
    yellow,
    green,
}

fn wait_seconds(l: Light): i32 {
    return match l {
        .red => 30,
        .green => 0,
    };
}

fn main(): i32 {
    return wait_seconds(.red);
}
```

## Optionals: `T?` and `null`

Ordinary Agni types can **never** be `null`. A `String` is always a real string; an `i32` is always
a real integer.

When a value genuinely might be absent — like looking up an item that isn't there — write **`T?`**.
A `T?` holds either a `T` or `null`. You **cannot** accidentally use a `T?` as if it were a `T`
(`E0102`):

```agni expect-error=E0102
module tour::opt_no_auto_unwrap;

fn main(): i32 {
    let maybe_score: i32? = 10;
    return maybe_score;
}
```

### Working with `T?`: `??` and `if let`

Agni gives you concise, crystal-clear tools for unwrapping optionals:

- **`opt ?? fallback`** — gives the inner value if present, or evaluates `fallback` if `null`.
- **`let x = opt ?? return ...;`** — unwraps into `x`, or exits early when `null` (also works with
  `break;` and `continue;` inside loops).
- **`if let x = opt { ... } else { ... }`** — runs the first branch with `x` bound to the value,
  or the `else` branch if `null`. Also works as a value expression!
- **`opt == null` / `opt != null`** — checks presence without unwrapping.

```agni run expect-output
module tour::optionals_demo;

import std::io;
import std::string::StringView;

fn find_port(name: StringView): u16? {
    return match name {
        "http" => 80,
        "https" => 443,
        _ => null,
    };
}

fn doubled_port(name: StringView): u16 {
    let p = find_port(name) ?? return 0;
    return p * 2;
}

fn main() fails io::IoError {
    let a = find_port("http") ?? 8080;
    let b = find_port("ftp") ?? 8080;
    try io::println($"http={a} ftp={b} doubled={doubled_port("https")}");

    if let port = find_port("https") {
        try io::println($"found https on {port}");
    } else {
        try io::println("not found");
    }
    return ok();
}
```

```output
http=80 ftp=8080 doubled=886
found https on 443
```

### What about chaining (`?.`)?

Agni does **not** use a `?.` optional-chaining operator. When unwrapping nested optionals, use
`if let` or early-return `?? return null;` — both keep control flow explicit and avoid silent chains
of nulls:

```agni run expect-output
module tour::opt_chain;

import std::io;

struct Profile {
    age: i32?;
}

struct User {
    profile: Profile?;
}

fn user_age(user: User?): i32? {
    let u = user ?? return null;
    let p = u.profile ?? return null;
    return p.age;
}

fn main() fails io::IoError {
    let u = User { profile: Profile { age: 29 } };
    let missing = User { profile: null };
    try io::println($"u={user_age(u) ?? -1} missing={user_age(missing) ?? -1}");
    return ok();
}
```

```output
u=29 missing=-1
```

## Key takeaways

- Use `enum` when a value is one of a closed set of shapes, with optional named payload fields.
- `match` forces you to handle every variant (`E0310`).
- `T?` explicitly marks values that may be `null`; plain `T` can never be `null`.
- Unwrap optionals safely with `??`, `?? return`, and `if let` (instead of `?.`).
- Note: `match` does not match `null` directly — use `if let` or `??` for optionals.

## Try it

1. Create an `enum Shape` with `.circle { r: f64 }` and `.rect { w: f64, h: f64 }`, and write a `match`
   function computing its area.
2. Add a third variant `.point` and run `agni check` to see the compiler point to the missing `match` arm.
3. Write `fn first_positive(a: i32?, b: i32?): i32` using `if let` and `??`.

## Go deeper

- [Manual Ch. 8: Optionals, enums and `match`](../manual/08-optionals-enums.md)
