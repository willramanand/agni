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

The broader L6.2 inventory must still audit the other chapters and add
a gate for untested limitations. Keep the earlier audit intact as evidence
for the revision it examined.
