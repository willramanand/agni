# The Agni Language Tour

Welcome to Agni! This tour is a gentle, hands-on introduction designed for **new programmers** and
**developers coming to Agni** from Python, JavaScript, Go, C, C++, or Rust.

Every chapter teaches one core idea at a time:

1. **Why** the concept exists and what problem it solves.
2. **Small, runnable programs** you can copy, run, and tweak.
3. **Key takeaways** and **Try it** checkpoints to lock in what you learned.
4. **Go deeper** links into the [Technical Manual](../manual/README.md) whenever you want the full rules.

Every Agni code block in this tour is automatically compiled and executed by the repository's test
harness (`tests/test_manual.py --docs docs/tour`), so every example reflects real, working Agni.

## How to follow along

Once [Agni is installed](01-getting-started.md#installing-agni), you can run any example by saving it
to a file such as `hello.agni` and running:

```bash
agni run hello.agni
```

Or create a package with `agni new my_app`, paste the example into `src/main.agni`, and run `agni run`.

## Chapters

| # | Chapter | What you'll learn |
|---|---|---|
| 1 | [Getting Started](01-getting-started.md) | What Agni is, installing, `agni new`, `agni run`, `module`, `fn main`, printing, comments |
| 2 | [Values and Types](02-values-and-types.md) | `let` vs `var`, `const`, numbers, `bool`, `char`, checked & wrapping math, `as`, `$"..."` |
| 3 | [Control Flow](03-control-flow.md) | `if`/`else` statements and values, `while`, `for`, `break`/`continue`, labels, `match` |
| 4 | [Functions and Modules](04-functions-and-modules.md) | Functions, explicit `return`, `=>`, `module`, `import`, `pub`, multi-file programs, packages |
| 5 | [Structs and Methods](05-structs-and-methods.md) | `struct`, fields, defaults, `{ .. }` literals, `..base`, methods, `Type::new` |
| 6 | [Enums and Optionals](06-enums-and-optionals.md) | Unit and payload `enum`s, exhaustive `match`, `T?`, `null`, `if let`, `??` |
| 7 | [Errors](07-errors.md) | `fails E`, `ok()`/`err()`, `try`, `wraps`, `std::result` combinators, `T?` vs `fails` |
| 8 | [Ownership and Moves](08-ownership-and-moves.md) | Copy types vs `own T` (`new`), explicit `move`, single owner, automatic drop, why no GC |
| 9 | [Borrowing](09-borrowing.md) | `&T` vs `&mut T`, zero lifetime annotations, `from` on returned borrows, `ref struct` |
| 10 | [Slices and Collections](10-slices-and-collections.md) | `T[N]`, `Slice<T>`/`SliceMut<T>`, `ArrayList<T>`, `Map<K, V>`, `String` vs `StringView` |
| 11 | [Generics and Interfaces](11-generics-and-interfaces.md) | `<T>`, `interface`, bounds like `T: Show`, closures `fn(A): R` |
| 12 | [Cleanup and Concurrency](12-cleanup-and-concurrency.md) | `defer`, `drop fn`, `linear`, `std::thread`, `async fn` & `await`, where to go next |

## After the tour

- [Agni Programmer's Manual](../manual/README.md) — deep reference chapters with edge cases and idioms.
- [Agni for Agents (and Rust/C/Zig programmers)](../agents/agni-for-agents.md) — compact translation table.
- [Standard Library Index](../std-index.md) — searchable list of public `std` types and functions.
