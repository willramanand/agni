# Testing claims about supported language features

The manual describes what the compiler accepts now. The specification also
records plans. A future feature needs a clear status so readers can tell
which examples they can use today.

## Evidence for a correction

Check the implementation and preserve the smallest example that distinguishes
the old claim from the current behavior. For a supported feature, run the
example and check an observable result. For a restriction, put a
`crux expect-error=CODE` example beside the explanation. Give that example
one reason to fail. A nearby positive example should show how to complete
the same task. The [manual runner](../../tests/test_manual.py) checks both
kinds of examples in the documentation build.

Use these pairs first for integer representations, interface defaults,
error conversion, destructor receivers and stored callbacks. Keep language
rules separate from proposed tooling such as opt-in error traces. A
documentation correction must preserve the behavior of the language.

## Verification

Run the changed manual chapters, check the diagnostic index and check
manual links. The first mention of a code can change the section shown
by the compiler and editor. Preserve an established link when the new
example is incidental. Check the standard library documentation when
a public comment changes.

## Remaining audit

The following manual topics still have “not yet” claims to verify. This
is a work list. Several paragraphs bundle independent claims, so each
needs its own probe before a support status can be assigned.

| Chapters | Claims to check | Where to test |
|---|---|---|
| 3 | Text constants, runtime interpolation, character access and concatenation | Manual. Reuse the existing runtime hole and handler examples. |
| 4, 6 | Const parameters on declarations and members, argument inference, arrays of borrowed records | Manual, one declaration form per example |
| 8 | Optional matching, comparison and constants, exits from value arms, bounds and pattern forms | Manual |
| 10 | Whole-module re-exports, glob imports and cycles | Manual with grouped `file=` blocks |
| 14 | Layout expressions in types, generic bitcasts and inline assembly | Manual for checking, target-specific tests for assembly output |
| 26 | Generator parameters, async signatures, recursion and individual await positions | Manual |
| 12, 21, 22 | Cross-linking, target profiles, child processes and binding C atomics | Compiler, library or binding tests that exercise the relevant command |

Chapter 13 explains reserved diagnostics and chapter 17 describes an edit
pending regeneration. Neither use of the phrase identifies a language
restriction. Keep the historical language review intact as evidence for
the revision it examined.

## Proposed enforcement

Use the existing [manual runner](../../tests/test_manual.py). Its
`expect-error` examples already fail if the compiler starts accepting a
program or stops reporting the expected diagnostic. The missing check
is whether each declared restriction has an example.

Reserve an explicit paragraph opening such as `**Not yet (E0901)**` for
one compiler restriction. While parsing a chapter, remember that paragraph
until the immediately following example. Use the runner's existing grouping
for multi-file examples and require the entry block to have the same
`expect-error` code. Report the chapter and opening line for a missing
example, intervening heading or mismatched code. Exercise these cases in
the runner self-test, including a successful file group and marker text
inside a code fence. Keep ordinary prose, production diagnostics and
historical documents outside the marker grammar.

For restrictions that require linking, executing a tool or choosing a
target, point to the relevant executable test. A plain source check cannot
verify those operations. Keep planned designs separate from the testable
behavior of the current compiler.
