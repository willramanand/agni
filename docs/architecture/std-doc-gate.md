# L6.3 standard library documentation gate

> Status — implemented. Reviewed at `89336185a`.

## Problem

The generated entry imports POSIX sockets alongside Winsock on Windows. Their C signatures disagree. On a Linux target, the compiler reaches the documentation checks and reports 943 missing public contracts and 37 invalid failure tags. Eleven of those tags belong to interface methods whose signatures the documentation checker ignores.

## Approach

Use the same target attributes as production imports in the generated entry. The compiler selects the platform, including when cross-compiling. Keep shared modules in both runs. Check requirement signatures with the function checker, retaining its checks for parameter names, result types, enum cases and repeated tags.

Document the existing public surface. Even protocol helpers can have downstream callers. Changing their visibility needs a separate compatibility decision. Use case names for enum failures and one description for other error types. Describe deferred failures on operation objects in prose because constructing an operation does not itself fail.

## Verification

Exercise valid and invalid requirement tags in the compiler tests. Build the generated entry on Windows and for a Linux target. Run the standard library examples on the host and check the generated standard library index and documentation links. A cross-target documentation build does not run Linux binaries.

## Implementation notes

`tests/test_doc_examples_std.py` gates only the POSIX and Windows ABI modules. The command line parser in `std::sys::windows::cmdline` remains portable. In `src/doc/check.cpp`, interface requirements use the same signature checks as other functions. `tests/test_compiler.py` covers valid tags, a missing parameter, an unknown or repeated enum case and a failure tag on an infallible method.

The host test compares the module paths in the JSON against the files in `stdlib/std`, excluding only the other ABI. For a cross-target check, pass the generated `main.agni` directly to `cruxc doc` with `--target linux-x64` and the same standard library root. Regenerate `docs/std-index.md` with `scripts/gen_std_index.py` when a public summary changes.

## L3.7 regression for the ABI collision

[A7 section 4](lang-review/07-concept-inventory-docs-diagnostics.md) found the collision in the generated entry.
L6.3 fixed the imports. The compiler must still reject incompatible declarations of the same C symbol.
On Windows, `std::context::wake` declares `wsa_bind` with the link name `bind` and a pointer-sized socket.
The POSIX declaration of `bind` takes an integer file descriptor.

The host documentation test checks the full module set and executes native examples.
`test_doc_std_abi_imports` uses the same import generator for a small entry on both Windows and Linux
targets. It checks the selected ABI and the portable command-line parser in the JSON without running
target code. Removing the POSIX guard on Windows must reproduce E0611 for `bind`.
`test_c_zeroed_and_twin_imports` separately checks that matching declarations in different modules
can share one symbol and that changing the signature fails.
