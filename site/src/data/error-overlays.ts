export interface ErrorOverlay {
  shortLabel: string;
  opening: string;
  failingSnippet?: string;
  fixedSnippet?: string;
  contextNote?: string;
  relatedCodes?: string[];
}

export const ERROR_OVERLAYS: Record<string, ErrorOverlay> = {
  E0202: {
    shortLabel: "Access conflicts with a live loan",
    opening:
      "A reference still needs access to a value that you are trying to change. Finish using the reference before changing the value.",
    failingSnippet: "let r = &x; x = 2; discard r;",
    fixedSnippet: "let r = &x; discard r; x = 2;",
    contextNote:
      "Both fragments assume a mutable integer named `x`. Moving the last use of `r` before the write ends the conflict.",
    relatedCodes: ["E0201", "E0204"],
  },
  E0201: {
    shortLabel: "Use after move",
    opening:
      "A value has already been moved to another owner, passed by value, or consumed by a call. Stop using the original binding after the move, or borrow it instead.",
    failingSnippet: "let moved = buf; discard buf.len();",
    fixedSnippet: "let len = buf.len(); let moved = buf; discard len;",
    contextNote:
      "Both fragments assume an owned non-Copy value named `buf` with a `.len()` method. Read what you need before moving, or borrow with `&buf`.",
    relatedCodes: ["E0202", "E0203", "E0205"],
  },
  E0204: {
    shortLabel: "Borrowed value escapes its owner",
    opening:
      "A returned or stored reference would outlive the value it borrows, or does not match the function's declared `from` source parameter.",
    failingSnippet: "fn first(a: &Buffer, b: &Buffer): Slice<u8> from a { return b.as_slice(); }",
    fixedSnippet: "fn first(a: &Buffer, b: &Buffer): Slice<u8> from b { return b.as_slice(); }",
    contextNote:
      "Both fragments assume `Buffer` exposes `as_slice(): Slice<u8>`. Match the `from` clause to every parameter the returned view can come from.",
    relatedCodes: ["E0202", "E0212"],
  },
  E0301: {
    shortLabel: "Unhandled `fails` result",
    opening:
      "A function declared with `fails` returned a result value that was ignored. Propagate it with `try`, handle both arms with `match`, or explicitly ignore it with `discard` when appropriate.",
    failingSnippet: "io::println(\"hello\");",
    fixedSnippet: "try io::println(\"hello\");",
    contextNote:
      "The fixed fragment assumes the enclosing function declares `fails io::IoError` (or a wrapping error type). Otherwise handle the result with `match`.",
    relatedCodes: ["E0302", "E0303"],
  },
  E0302: {
    shortLabel: "`try` outside fallible function",
    opening:
      "The `try` operator propagates errors to the caller, so the enclosing function must declare a compatible `fails` error type.",
    failingSnippet: "fn run() { try io::println(\"hello\"); }",
    fixedSnippet: "fn run() fails io::IoError { try io::println(\"hello\"); return ok(); }",
    contextNote:
      "Both fragments assume `std::io` is imported. Declare `fails` on the enclosing function or handle the call locally with `match`.",
    relatedCodes: ["E0301", "E0303"],
  },
  E0102: {
    shortLabel: "Type mismatch",
    opening:
      "An expression's type does not match what the binding, parameter, return type, or operator expects. Agni does not perform implicit narrowing conversions between numeric types.",
    failingSnippet: "let n: i32 = 42; let small: u8 = n;",
    fixedSnippet: "let n: i32 = 42; let small: u8 = n as u8;",
    contextNote:
      "Both fragments are isolated statements showing explicit conversion with `as`. Prefer checked conversions when input values can exceed the target range.",
    relatedCodes: ["E0104", "E0301"],
  },
};
