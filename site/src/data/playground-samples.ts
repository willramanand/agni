export interface PlaygroundSample {
  id: string;
  title: string;
  description: string;
  filename: string;
  code: string;
  localOnly: boolean;
  localOnlyReason?: string;
  localCommands: string[];
  expectedOutput: string;
  relatedDocs: { label: string; to: string }[];
  relatedPackages: string[];
}

export const PLAYGROUND_SAMPLES: PlaygroundSample[] = [
  {
    id: "hello",
    title: "Hello World",
    description: "Print formatted output with checked std::io::println error handling.",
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
    localOnly: false,
    localCommands: ["agni new hello-demo", "agni run hello.agni"],
    expectedOutput: "hello\nx = 42, hex 002A\n(exit code 0)",
    relatedDocs: [
      { label: "Ch. 01 · A Tour of Agni", to: "/docs/01-tour" },
      { label: "Ch. 20 · I/O & Formatting", to: "/docs/20-io" },
    ],
    relatedPackages: [],
  },
  {
    id: "structs",
    title: "Structs & Interfaces",
    description: "Value structs, contextual literals, and explicit interface conformance.",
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
    localOnly: false,
    localCommands: ["agni new structs-demo", "agni check structs.agni"],
    expectedOutput: "check passed\n(exit code 0)",
    relatedDocs: [
      { label: "Ch. 04 · Structs & Methods", to: "/docs/04-structs-methods" },
      { label: "Ch. 16 · Operators & Interfaces", to: "/docs/16-operators" },
    ],
    relatedPackages: [],
  },
  {
    id: "ownership",
    title: "Ownership & Move",
    description: "Allocate an owned value, borrow mutably to update it, and transfer with move.",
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
    localOnly: false,
    localCommands: ["agni new ownership-demo", "agni run ownership.agni"],
    expectedOutput: "(no stdout)\n(exit code 42)",
    relatedDocs: [
      { label: "Ch. 05 · Ownership", to: "/docs/05-ownership" },
      { label: "Ch. 06 · Borrowing", to: "/docs/06-borrowing" },
    ],
    relatedPackages: [],
  },
  {
    id: "errors",
    title: "Typed Errors & wraps",
    description: "Propagate checked errors with fails, try, wraps chains, and exhaustive match.",
    filename: "results.agni",
    code: `module results;

enum ReadError { invalid, }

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
    localOnly: false,
    localCommands: ["agni new errors-demo", "agni run results.agni"],
    expectedOutput: "(no stdout)\n(exit code 42)",
    relatedDocs: [
      { label: "Ch. 09 · Errors & Results", to: "/docs/09-errors" },
      { label: "Ch. 08 · Optionals & Enums", to: "/docs/08-optionals-enums" },
    ],
    relatedPackages: [],
  },
  {
    id: "weft-api",
    title: "Weft Web API (local-only)",
    description: "HTTP service manifest using Weft and Validate from pkg.agnilang.org.",
    filename: "agni.toml",
    code: `# Local-only package project manifest (requires network fetch & socket bind)
[package]
name = "hello-weft"
version = "0.1.0"

[dependencies]
weft = "0.3.0"
validate = "0.3.0"`,
    localOnly: true,
    localOnlyReason:
      "Requires fetching external packages from pkg.agnilang.org and binding a local TCP socket. Never executed in a remote browser sandbox.",
    localCommands: ["agni new hello-weft", "agni fetch", "agni check", "agni run"],
    expectedOutput:
      "Consult https://pkg.agnilang.org/packages/weft for the current starter handler and HTTP response output.",
    relatedDocs: [
      { label: "Ecosystem · Weft Guide", to: "/ecosystem/weft" },
      { label: "Ch. 26 · Async & Concurrency", to: "/docs/26-async" },
    ],
    relatedPackages: ["weft", "validate"],
  },
  {
    id: "rhift-gpu",
    title: "Rhift GPU Window (local-only)",
    description: "Native GPU rendering & windowing manifest pairing Rhift with Seam.",
    filename: "agni.toml",
    code: `# Local-only graphics project manifest (requires GPU driver & native window)
[package]
name = "hello-rhift"
version = "0.1.0"

[dependencies]
rhift = "0.3.0"
seam = "0.3.0"`,
    localOnly: true,
    localOnlyReason:
      "Requires local GPU drivers, shader compilation, and native desktop window presentation via Seam. Run on your workstation.",
    localCommands: ["agni new hello-rhift", "agni fetch", "agni check", "agni run"],
    expectedOutput:
      "Consult https://pkg.agnilang.org/packages/rhift and https://pkg.agnilang.org/packages/seam for native window and frame loop prerequisites.",
    relatedDocs: [
      { label: "Ecosystem · Rhift Guide", to: "/ecosystem/rhift" },
      { label: "Ecosystem · Seam Guide", to: "/ecosystem/seam" },
    ],
    relatedPackages: ["rhift", "seam"],
  },
];

export const PLAYGROUND_SAMPLE_BY_ID: Record<string, PlaygroundSample> = Object.fromEntries(
  PLAYGROUND_SAMPLES.map((s) => [s.id, s]),
);
