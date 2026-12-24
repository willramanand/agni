# 3. Control Flow

A useful program reacts to data: it chooses between paths, repeats work until done, and branches
cleanly over cases. Agni's control flow keeps every branch explicit — conditions must be `bool`
(no accidental `if (x)` on an integer) and every body uses curly braces `{ ... }`.

## `if` / `else` as a statement

When you want to *do* different things based on a condition, use `if` / `else if` / `else` with
parentheses around the condition:

```agni run expect-output
module tour::if_stmt;

import std::io;

fn main() fails io::IoError {
    let temp = 18;
    if (temp >= 25) {
        try io::println("warm");
    } else if (temp >= 10) {
        try io::println("mild");
    } else {
        try io::println("cold");
    }
    return ok();
}
```

```output
mild
```

Using a number as a condition fails at compile time (`E0102`) — write `if (count != 0)` instead:

```agni expect-error=E0102
module tour::no_truthiness;

fn main(): i32 {
    let count = 1;
    if (count) {
        return 1;
    }
    return 0;
}
```

## `if` / `else` as a value expression

Often you just want to *pick a value*. Instead of creating an uninitialized variable or a redundant
`var`, write `if cond { a } else { b }` directly where a value is expected. Notice:
- No parentheses are needed around the condition.
- Both arms must produce the same type.
- The last line of each arm has **no semicolon**.

```agni run expect-output
module tour::if_expr;

import std::io;

fn label(score: i32): i32 {
    return if score >= 90 { 100 } else if score >= 50 { score } else { 0 };
}

fn main() fails io::IoError {
    let is_member = true;
    let price = if is_member {
        let discount = 5;
        20 - discount
    } else {
        20
    };
    try io::println($"price={price} label={label(72)}");
    return ok();
}
```

```output
price=15 label=72
```

## Loops: `while`, `for`, `break`, and `continue`

### `while` (including infinite loops)

A `while (condition)` loop repeats as long as `condition` is `true`. When you want a loop that runs
until an internal `break`, write `while (true)` (Agni uses `while (true)` rather than a separate
`loop` keyword).

- `break;` exits the loop immediately.
- `continue;` skips the rest of the current iteration and starts the next one.

```agni run expect-output
module tour::while_loop;

import std::io;

fn main() fails io::IoError {
    var n = 0;
    while (true) {
        n += 1;
        if (n == 2) {
            continue;
        }
        try io::println($"step {n}");
        if (n == 4) {
            break;
        }
    }
    return ok();
}
```

```output
step 1
step 3
step 4
```

### `for` loops with ranges

To count through numbers, use `for (i in start..end)` (stops *before* `end`) or
`for (i in start..=end)` (*includes* `end`). Parentheses around the header are required:

```agni run expect-output
module tour::for_ranges;

import std::io;

fn main() fails io::IoError {
    var sum = 0;
    for (i in 1..=5) {
        sum += i;
    }
    var count = 0;
    for (i in 0..3) {
        count += 1;
        discard i;
    }
    try io::println($"sum={sum} count={count}");
    return ok();
}
```

```output
sum=15 count=3
```

You can also write C-style loops when you need a custom step:

```agni run expect-output
module tour::for_c_style;

import std::io;

fn main() fails io::IoError {
    for (var i = 10; i > 0; i -= 3) {
        try io::println($"{i}");
    }
    return ok();
}
```

```output
10
7
4
1
```

### Labeled loops

When loops are nested, you can give an outer `while` or `for` a label like `outer:` and jump to it
with `break outer;` or `continue outer;`. Every scope left behind is still cleaned up properly.

```agni run expect-output
module tour::labels;

import std::io;

fn main() fails io::IoError {
    var found = -1;
    rows: for (r in 0..5) {
        for (c in 0..5) {
            if (r * c == 6) {
                found = r * 10 + c;
                break rows;
            }
        }
    }
    try io::println($"found={found}");
    return ok();
}
```

```output
found=23
```

## `match` on values and ranges

When you have several cases to check, long `if / else if` chains get noisy and it's easy to forget a
case. `match` checks **every** case cleanly — and the compiler verifies you didn't miss one or write
an unreachable duplicate.

On integers and `char`s, you can match:
- Single literals (`0`, `'a'`)
- Half-open ranges (`0..10`) and inclusive ranges (`'a'..='z'`)
- Multiple patterns joined with `|`
- A catch-all wildcard `_`

```agni run expect-output
module tour::match_values;

import std::io;

fn http_kind(code: i32): i32 {
    return match code {
        200..300 => 2,
        400 | 404 => 4,
        500..=599 => 5,
        _ => 0,
    };
}

fn char_bucket(c: char): i32 {
    return match c {
        'a'..='z' | 'A'..='Z' => 1,
        '0'..='9' => 2,
        _ => 3,
    };
}

fn main() fails io::IoError {
    try io::println($"204->{http_kind(204)} 404->{http_kind(404)} 503->{http_kind(503)}");
    try io::println($"g->{char_bucket('g')} 7->{char_bucket('7')} !->{char_bucket('!')}");
    return ok();
}
```

```output
204->2 404->4 503->5
g->1 7->2 !->3
```

`match` shines even brighter with enums, which we'll meet in [Chapter 6](06-enums-and-optionals.md).

## Key takeaways

- Conditions in `if` and `while` must be `bool` — never integers.
- Use `if cond { a } else { b }` as a value expression; both arms need the same type.
- Use `while (true)` with `break` and `continue` for open-ended loops.
- Prefer `for (i in 0..n)` and `for (i in 1..=n)` for counting; use labels like `outer:` for nested exits.
- `match` handles literals, ranges (`..`, `..=`), alternatives (`|`), and `_` exhaustively.

## Try it

1. Write a FizzBuzz loop using `for (n in 1..=15)` and `if`/`else if`/`else`.
2. Rewrite an `if (x == 1) ... else if (x == 2 || x == 3) ...` chain as a `match` expression.
3. Use a labeled outer loop to stop searching a 2D grid as soon as `r + c == 7`.

## Go deeper

- [Manual Ch. 1: A tour of Agni](../manual/01-tour.md)
- [Manual Ch. 8: Optionals, enums and `match`](../manual/08-optionals-enums.md)
- [Manual Ch. 11: Loops over ranges and views](../manual/11-arrays-views.md#loops-over-ranges-and-views)
