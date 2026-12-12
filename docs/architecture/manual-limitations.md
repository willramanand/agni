# Testing claims about supported language features

> Status — implemented. Reviewed at `89336185a`.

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

## Executable checks

Start a compiler restriction paragraph with `**Not yet (E0901)**`, substituting
the actual diagnostic. The next example must have the same `expect-error`
code. In a group of `file=` blocks the last file is the entry point. The
[manual runner](../../tests/test_manual.py) checks this pairing and runs the
example. A successful compilation or a missing diagnostic fails the test.

The [runner tests](../../tests/test_manual_selftest.py) cover intervening
headings, missing examples, malformed markers, ignored examples, mismatched
diagnostics, groups and formerly rejected programs that now compile.
The parser checks a paragraph at a time so a line break cannot separate
the words of a restriction. It recognizes phrases such as `not yet implemented`,
`not available yet`, `for now` and `lands later`. It leaves the diagnostic index,
inline code and descriptions of a pending edit or a reserved diagnostic alone.
Reviewers still need to compare the meaning of the prose with the examples.

The manual covers text, constant parameters, borrowed records, optional
values, patterns, imports, layout queries, ownership, linear elements,
generic callbacks and async suspension with source examples. Other
restrictions need tests that exercise more than source checking.

| Manual chapter | Operation | Executable evidence |
|---|---|---|
| [Toolchain](../manual/02-toolchain.md) | Reject a dependency table containing a `registry` field with `PKG0901` | The [manifest reader](../../src/project.cpp) accepts `path` and `git` sources. Run `crux check --offline` with `registry = "example"` under `[dependencies.item]`. |
| [Targets](../manual/12-targets.md) | Emit objects for a different profile and reject cross-linking | `test_cross_object_emission` and `test_embedded_runtime` in [the compiler tests](../../tests/test_compiler.py) |
| [C interop](../manual/17-c-interop.md) | Reject packed and bitfield records with `E0614` when generating a header | The [C header tests](../../tests/interop_twins/test_c_header.py) build libraries with `--emit-header`. |
| [C interop](../manual/17-c-interop.md) | Check which profiles accept records containing half floats and SIMD vectors by value | `refusals` in the [C record tests](../../tests/interop_twins/test_c_structs.py) checks both x86-64 and ARM64 profiles. |
| [OS and files](../manual/21-os-files.md) | Start a child process and observe its exit | `test_ro1_process_spawn_and_security` in [the compiler tests](../../tests/test_compiler.py) |
| [Atomics](../manual/22-atomics.md) | Skip C declarations with atomic fields or parameters while binding ordinary functions | `idiom_cases` in [the binding tests](../../tests/bind_c/test_bind_c.py) |

The specification also describes proposed behavior. A proposed diagnostic
can differ from the diagnostic emitted today, as in the [assembly example](../manual/14-unsafe-raw-memory.md).
Keep the historical language review intact as evidence for the revision it
examined.
