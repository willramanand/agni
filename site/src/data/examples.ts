export type VerificationStatus = "verified" | "check-only" | "local-only";

export interface CuratedExample {
  slug: string;
  title: string;
  goal: string;
  prerequisites: string[];
  filename: string;
  code: string;
  commands: string[];
  expectedOutput: string;
  verificationStatus: VerificationStatus;
  verificationNote: string;
  relatedDocs: { label: string; to: string }[];
  relatedErrors: { code: string; label: string }[];
  relatedPackages: string[];
  keywords: string[];
}

export const CURATED_EXAMPLES: CuratedExample[] = [
  {
    slug: "hello-world",
    title: "Hello World",
    goal: "Confirm your Agni installation compiles, links, and prints deterministic stdout output.",
    prerequisites: ["Agni toolchain on PATH", "Native LLVM / linker prerequisites for your OS"],
    filename: "hello.agni",
    code: `module demo::hello;

import std::io;

fn run() fails io::IoError {
    let x: i32 = 42;
    try io::println("hello");
    try io::println($"x = {x}, hex {x:X4}");
    return ok();
}

fn main(): i32 {
    match run() {
        ok() => {
            return 0;
        },
        err(_) => {
            return 1;
        },
    }
}`,
    commands: ["agni run hello.agni"],
    expectedOutput: `hello\nx = 42, hex 002A\n(exit code 0)`,
    verificationStatus: "verified",
    verificationNote: "Mirrors the checked manual snippet in Chapter 20 (io::print_hello).",
    relatedDocs: [
      { label: "Ch. 01 · A Tour of Agni", to: "/docs/01-tour" },
      { label: "Ch. 20 · I/O & Formatting", to: "/docs/20-io" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled fails result" },
      { code: "E9002", label: "Native link failure" },
    ],
    relatedPackages: [],
    keywords: ["hello", "stdout", "print", "println", "quickstart", "first program"],
  },
  {
    slug: "values-inference",
    title: "Values & Inference",
    goal: "Use let/var bindings, explicit numeric conversions, and checked scalar arithmetic.",
    prerequisites: ["Agni toolchain on PATH"],
    filename: "scalars.agni",
    code: `module examples::scalars;

fn scale(value: f32): f64 {
    return (value * 2.0) as f64;
}

fn main(): i32 {
    let count: usize = 21;
    return scale(count as f32) as i32;
}`,
    commands: ["agni run scalars.agni"],
    expectedOutput: `(no stdout)\n(exit code 42)`,
    verificationStatus: "verified",
    verificationNote: "Matches repository fixture examples/scalars.agni.",
    relatedDocs: [
      { label: "Ch. 01 · let and var", to: "/docs/01-tour" },
      { label: "Ch. 03 · Types & Conversions", to: "/docs/03-types" },
    ],
    relatedErrors: [
      { code: "E0102", label: "Type mismatch / narrowing conversion" },
      { code: "E0104", label: "Assignment to immutable binding" },
      { code: "E0501", label: "Constant overflow" },
    ],
    relatedPackages: [],
    keywords: ["values", "inference", "scalars", "cast", "let", "var", "arithmetic"],
  },
  {
    slug: "structs-interfaces",
    title: "Structs & Interfaces",
    goal: "Compose value structs with contextual literals and declare explicit interface conformances.",
    prerequisites: ["Agni toolchain on PATH"],
    filename: "structs.agni",
    code: `module examples::structs;

interface Describe {
    fn score(self: &Self): i32;
}

struct Position {
    x: i32;
    y: i32;
}

struct Player impl Describe {
    position: Position;
    health: u8;
}

fn Player.score(self: &Self): i32 {
    return self.position.x + self.position.y;
}

fn create_player(): Player {
    return { position: { x: 20, y: 21 }, health: 100 };
}

fn main(): i32 {
    var player = create_player();
    let snapshot = player;
    player.position.x += 1;
    return player.score() - snapshot.position.x + 20;
}`,
    commands: ["agni check structs.agni"],
    expectedOutput: `check passed (exit code 0)`,
    verificationStatus: "check-only",
    verificationNote:
      "Base struct initialization mirrors examples/structs.agni; interface conformance form is documented in Chapter 04.",
    relatedDocs: [
      { label: "Ch. 04 · Structs & Methods", to: "/docs/04-structs-methods" },
      { label: "Ch. 16 · Operators & Interfaces", to: "/docs/16-operators" },
    ],
    relatedErrors: [
      { code: "E0103", label: "Missing struct field" },
      { code: "E0412", label: "Missing interface method" },
      { code: "E0413", label: "Interface signature mismatch" },
    ],
    relatedPackages: [],
    keywords: ["structs", "interfaces", "impl", "methods", "contextual literal"],
  },
  {
    slug: "ownership",
    title: "Ownership & Borrowing",
    goal: "Allocate owned values, borrow mutably for updates, and transfer ownership explicitly with move.",
    prerequisites: ["Agni toolchain on PATH"],
    filename: "ownership.agni",
    code: `module demo::ownership;

struct Counter {
    value: i32;
}

fn Counter.create(): own Counter {
    return new Counter { value: 40 };
}

fn Counter.add(self: &mut Counter, amount: i32) {
    self.value += amount;
}

fn main(): i32 {
    var counter = Counter.create();
    counter.add(2);
    let transferred = move counter;
    return transferred.value;
}`,
    commands: ["agni run ownership.agni"],
    expectedOutput: `(no stdout)\n(exit code 42)`,
    verificationStatus: "verified",
    verificationNote: "Matches repository fixture examples/ownership.agni.",
    relatedDocs: [
      { label: "Ch. 05 · Ownership", to: "/docs/05-ownership" },
      { label: "Ch. 06 · Borrowing", to: "/docs/06-borrowing" },
    ],
    relatedErrors: [
      { code: "E0201", label: "Use after move" },
      { code: "E0202", label: "Conflicting borrow" },
      { code: "E0204", label: "Dangling borrow" },
      { code: "E0205", label: "Explicit move required" },
    ],
    relatedPackages: [],
    keywords: ["ownership", "move", "borrow", "own", "memory safety"],
  },
  {
    slug: "error-handling",
    title: "Error Handling",
    goal: "Propagate typed errors with fails, try, wraps chains, and exhaustive match.",
    prerequisites: ["Agni toolchain on PATH"],
    filename: "results.agni",
    code: `module results;

enum ReadError { invalid, }

// \`io wraps ReadError\`: a \`try\` / \`return\` of a ReadError result in a \`fails LoadError\` fn wraps it.
enum LoadError { missing, io wraps ReadError, }

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn answer(): i32 fails LoadError {
    let value = try read_value(true);
    return ok(value + 2);
}

fn fallback(): i32 fails LoadError => read_value(false);

fn main(): i32 {
    let code = match fallback() {
        ok(value) => value,
        err(error) => match error {
            .missing => 1,
            .io { cause } => 0,
        },
    };
    return match answer() {
        ok(value) => value + code,
        err(error) => 1,
    };
}`,
    commands: ["agni run results.agni"],
    expectedOutput: `(no stdout)\n(exit code 42)`,
    verificationStatus: "verified",
    verificationNote: "Matches repository fixture examples/results.agni.",
    relatedDocs: [
      { label: "Ch. 09 · Errors & Results", to: "/docs/09-errors" },
      { label: "Ch. 08 · Optionals & Enums", to: "/docs/08-optionals-enums" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled result" },
      { code: "E0302", label: "try outside fallible function" },
      { code: "E0304", label: "Invalid wraps conversion" },
      { code: "E0310", label: "Non-exhaustive match" },
    ],
    relatedPackages: [],
    keywords: ["errors", "fails", "try", "wraps", "match", "result"],
  },
  {
    slug: "web-api-weft",
    title: "Web API with Weft",
    goal: "Declare a Weft web service project and verify dependency wiring via pkg.agnilang.org.",
    prerequisites: [
      "Agni toolchain on PATH",
      "Access to pkg.agnilang.org or local package cache",
      "Weft package documentation for exact current handler signatures",
    ],
    filename: "agni.toml",
    code: `[package]
name = "hello-weft"
version = "0.1.0"

[dependencies]
weft = "0.3.0"
validate = "0.3.0"`,
    commands: [
      "agni fetch",
      "agni check",
      "agni run",
    ],
    expectedOutput: `Consult https://pkg.agnilang.org/packages/weft for the current starter handler and response output.`,
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Verify current Weft version and route handler API on pkg.agnilang.org before copying into production.",
    relatedDocs: [
      { label: "Ecosystem · Weft Guide", to: "/ecosystem/weft" },
      { label: "Ch. 26 · Async & Concurrency", to: "/docs/26-async" },
      { label: "Ch. 28 · Networking, Crypto & Compression", to: "/docs/28-net-crypto-compress" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled fails result" },
      { code: "E0923", label: "Guard held across await" },
    ],
    relatedPackages: ["weft", "validate", "loom"],
    keywords: ["web api", "web framework", "weft", "http", "server", "rest"],
  },
  {
    slug: "sqlite-warp",
    title: "SQLite with Warp",
    goal: "Pair Warp with the sql-sqlite driver for typed local database access.",
    prerequisites: [
      "Agni toolchain on PATH",
      "SQLite native development/link library if required by sql-sqlite",
      "Access to pkg.agnilang.org or local package cache",
    ],
    filename: "agni.toml",
    code: `[package]
name = "notes-sqlite"
version = "0.1.0"

[dependencies]
warp = "0.3.0"
sql-sqlite = "0.3.0"`,
    commands: [
      "agni fetch",
      "agni check",
      "agni run",
    ],
    expectedOutput: `Consult https://pkg.agnilang.org/packages/warp and https://pkg.agnilang.org/packages/sql-sqlite for current query examples and native link prerequisites.`,
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Exact query builder signatures follow the published Warp and sql-sqlite package versions.",
    relatedDocs: [
      { label: "Ecosystem · Warp Guide", to: "/ecosystem/warp" },
      { label: "Ch. 09 · Errors & Results", to: "/docs/09-errors" },
      { label: "Ch. 19 · Collections", to: "/docs/19-collections" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled database error" },
      { code: "E9002", label: "Missing native SQLite library at link time" },
    ],
    relatedPackages: ["warp", "sql-sqlite", "sql-table"],
    keywords: ["sql", "sqlite", "warp", "database", "storage"],
  },
  {
    slug: "cli-cord",
    title: "CLI with Cord",
    goal: "Set up a command-line utility project with Cord for typed flags and subcommands.",
    prerequisites: [
      "Agni toolchain on PATH",
      "Access to pkg.agnilang.org or local package cache",
    ],
    filename: "agni.toml",
    code: `[package]
name = "my-tool"
version = "0.1.0"

[dependencies]
cord = "0.3.0"
yaml = "0.3.0"`,
    commands: [
      "agni fetch",
      "agni check",
      "agni run -- --help",
    ],
    expectedOutput: `Prints generated CLI usage and subcommand help from your Cord definition.`,
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Check https://pkg.agnilang.org/packages/cord for the current subcommand API.",
    relatedDocs: [
      { label: "Ecosystem · Cord Guide", to: "/ecosystem/cord" },
      { label: "Ch. 02 · Toolchain & CLI", to: "/docs/02-toolchain" },
      { label: "Ch. 20 · I/O & Formatting", to: "/docs/20-io" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled parse/IO error" },
      { code: "E0005", label: "Invalid CLI/configuration input" },
    ],
    relatedPackages: ["cord", "yaml", "syn"],
    keywords: ["cli", "command line", "cord", "flags", "subcommands", "tool"],
  },
];

export const EXAMPLE_BY_SLUG: Record<string, CuratedExample> = Object.fromEntries(
  CURATED_EXAMPLES.map((ex) => [ex.slug, ex]),
);
