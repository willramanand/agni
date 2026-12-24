# 1. Getting Started

## Why Agni?

Software runs on real machines with finite memory and real CPUs. Many languages force you to pick
between two extremes:

- **Fast and low-level** languages (like C) give you direct control over memory, but tiny mistakes
  can silently corrupt data or crash unpredictably.
- **Safe and convenient** languages (like Python or JavaScript) catch many mistakes, but trade away
  predictable speed and rely on a background garbage collector.

**Agni** aims for the sweet spot: **fast native programs, clear readable syntax, and strong safety
checked before your code ever runs** — with no garbage collector pausing your program.

## Installing Agni

Download the release archive for Windows x64 or Linux x64 from the
[Agni releases](https://github.com/willramanand/agni/releases) or follow the
[installer instructions](https://agnilang.org/install), add its `bin` directory to your `PATH`, and
verify it in a terminal:

```bash
agni --version
```

You also need LLVM 23 on your machine (and Visual Studio C++ Build Tools on Windows, or Clang/LLD
and libc headers on Linux). See the [Toolchain chapter](../manual/02-toolchain.md#installation) if
you need platform-specific setup notes.

## Your first project: `agni new` and `agni run`

The fastest way to start a project is `agni new`:

```bash
agni new hello
cd hello
agni run
```

`agni new hello` creates a package folder with `agni.toml` (the project manifest) and
`src/main.agni` (your entry file). `agni run` checks, compiles, and executes it.

You can also run a single standalone `.agni` file without creating a package:

```bash
agni run hello.agni
```

## Hello, World!

Let's look at a complete Agni program that prints a greeting:

```agni run expect-output
module tour::hello;

import std::io;

// Every Agni program starts running in `main`.
fn main() fails io::IoError {
    try io::println("Hello, world!");
    return ok();
}
```

```output
Hello, world!
```

Let's walk through every single line:

- `module tour::hello;` — names this file's module. Every `.agni` file starts with a `module` line.
  You'll see how module names match folder paths in [Chapter 4](04-functions-and-modules.md).
- `import std::io;` — brings in Agni's standard input/output module so we can write to the terminal.
- `// ...` — a **line comment**. The compiler ignores everything from `//` to the end of the line.
  Use `///` directly above functions or types for documentation comments that tools like `agni doc`
  can display.
- `fn main() fails io::IoError` — defines the entry function `main`. Writing to stdout can
  theoretically fail (for example, if a pipe is closed), so `main` declares `fails io::IoError`.
- `try io::println("Hello, world!");` — prints text followed by a newline. `try` handles the
  possible `IoError` by returning it early from `main` if something goes wrong. (If `main` returns
  an error, Agni prints `error: ...` and exits with status `1`.)
- `return ok();` — signals that `main` succeeded. Agni always uses an explicit `return`.

### Programs that return an exit code

If a program doesn't print anything, `main` can simply return an integer exit code (by convention,
`0` means success):

```agni run expect-exit=0
module tour::exit_code;

fn main(): i32 {
    return 0;
}
```

Or omit the return type altogether (`fn main() { ... }`), which means `void` and exits with `0`
automatically.

## Comments

Agni supports single-line comments, block comments, and doc comments:

```agni run expect-output
module tour::comments;

import std::io;

/// Greets the reader with a friendly message.
fn greet() fails io::IoError {
    // Line comments are great for short notes.
    /* Block comments can explain
       a longer thought across lines. */
    try io::println("Comments are for humans!");
    return ok();
}

fn main() fails io::IoError {
    try greet();
    return ok();
}
```

```output
Comments are for humans!
```

## Key takeaways

- `agni new NAME` creates a starter package; `agni run` compiles and executes it.
- Every file begins with `module some::name;`.
- Programs start in `main`. Use `return ok();` when `main` declares `fails io::IoError`, or return
  an integer like `i32` for an explicit exit code.
- Agni has no hidden macros for printing: call `try io::println("...")` after `import std::io;`.
- Use `//` for line comments, `/* ... */` for block comments, and `///` for doc comments.

## Try it

1. Run `agni new greeter`, replace `src/main.agni` with the Hello, World example, and run `agni run`.
2. Change `Hello, world!` to greet yourself by name and add a second `try io::println(...)` line.
3. Try removing `try` from `io::println(...)` and run `agni check` — notice how the compiler politely
   reminds you to handle the error result.

## Go deeper

- [Manual Ch. 1: A tour of Agni](../manual/01-tour.md)
- [Manual Ch. 2: The toolchain (`agni`)](../manual/02-toolchain.md)
- [Manual Ch. 20: Input, output and exit (`std::io`)](../manual/20-io.md)
