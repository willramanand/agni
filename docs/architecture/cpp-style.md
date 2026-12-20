# Compiler C++ style

> Status — accepted. Reviewed at `5898a9c87`.

Use the [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html)
as reviewed on 2026-12-19 for first-party host C++ and its tests. The gate
covers `src/base/`, `tests/base/`, `src/platform/`, `tests/platform/`, `src/driver/`,
`tests/driver/`, `src/cli/`, `tests/cli/`, `src/integrations/veyl/`, `src/package/`,
`src/backend/llvm/`, `tests/backend/llvm/`, `src/backend/x64/` and `tests/backend/x64/`.
Other directories retain their local or root formatter until their migration.
Vendor code, generated tables and custom
runtime builds have separate ownership and build rules.

The LLVM binding table uses one spelling for a C entry point, its address
lookup and the corresponding function pointer. Only LLVM-prefixed fields
expanded from the two binding macros inside the table keep C spelling.
Handwritten fields and other records still use lower case.

## Run the gates

Start with a configured Ninja build with `BUILD_TESTING=ON`. Use the matching
configuration for a multi-config build. For example, in a Release build run

```sh
cmake --build build --config Release --target cpp-style
cmake --build build --config Release --target quality
```

The first target exercises positive and negative fixtures, validates the
effective check list and checks complete migrated files. The second runs
formatting and the existing analyzer, bugprone, performance and modernization
checks over the host inventory. Both write JSON coverage reports to the build
directory. The pre-push hook narrows ordinary tidy work by Git range and runs
the full pilot. The independent compiler quality workflow checks the CMake
graph and both gates on every pull request and branch push.

## Rules under test

- Use lowercase underscore paths, `.cc` implementations, `.h` headers and
  `_test.cc` tests. When a matching header exists, include it before any
  other directive or code. Test executables need no corresponding header.
  Derive the guard from the repository path, e.g. `AGNI_SRC_BASE_INTERNER_H_`.
  A matching implementation or test must include its own header first.
  For headers with neither, the gate follows direct and transitive includes
  to compiled consumers. It compiles each header alone and runs tidy on an
  unconditional include under every distinct consumer configuration. An
  unresolved graph or a header with no compiled consumer fails the check.
  The checker parses it alone with the flags from each owning compile command.
- Use Google's clang-format profile, two spaces, LF endings and the 80-column
  setting. The gate checks that a second format pass leaves the file unchanged.
  Review formatter-permitted long lines with their context. Keep formatting
  enabled throughout each migrated file.
- Use PascalCase types and ordinary C++ functions, lowercase underscore names
  for variables and namespaces, and a trailing underscore on class fields.
  Struct fields omit that suffix. Use `kPascalCase` for named constants and
  enum values. The additional rules in [cpp-style.yaml](../../scripts/cpp-style.yaml)
  use Clang AST matchers to distinguish class and struct fields and preserve
  functions with C linkage. The exact accessor and standard string interface
  names in the method exception list keep their conventional spellings.
- Review any implicit conversion individually. The interner's conversions from
  strings, string views and C strings and to string references and string views
  preserve existing overload resolution and caller behavior. Keep exceptions
  scoped to the affected declarations and reassess them if that API changes.
  Review lifetime, synchronization and exception handling separately from lint.

## Windows SDK headers

On Windows, include Win32 APIs through `<windows.h>` and UCRT file and sharing
APIs through `<io.h>` and `<share.h>`. LLVM 23.1.1 reports the public headers
as unused and asks for their underlying SDK files directly. The affected
includes carry `IWYU pragma: keep`. The include-cleaner exception in
[cpp-style.yaml](../../scripts/cpp-style.yaml) matches only these providers
under `Windows Kits/10/Include/<version>/{um,shared,ucrt}/`.

- `basetsd.h`, `consoleapi.h`, `errhandlingapi.h`, `fileapi.h`, `handleapi.h`,
  `minwinbase.h`, `minwindef.h`, `processenv.h`, `processthreadsapi.h`,
  `stringapiset.h`, `synchapi.h`, `WinBase.h`, `winerror.h`, `WinNls.h` and
  `winnt.h` supply the Win32 types and operations.
- `corecrt_io.h`, `corecrt_share.h`, `corecrt_wio.h`, `corecrt_wstdio.h`, `corecrt_wstdlib.h` and
  `corecrt_wstring.h` supply the UCRT declarations.

The fixture uses a project `fileapi.h` to check that indirect project includes
still fail. Recheck the SDK diagnostics before carrying this exception to a
new LLVM release.

## Updating the pilot

Use matching releases of clang++, clang-format and clang-tidy. The configured
`AGNI_LLVM_VERSION` must match all three exactly. Windows development uses
23.1.1, compiler quality CI uses the checksum-pinned Linux 23.1.6 archive, and
the checker also accepts the Linux 23.1.7 and 23.1.8 configurations. To update
a pin, review the guide and tool changes, update the version list and affected
archive digest together, and rerun the fixtures and gates. Inspect changes in
diagnostics and formatting before adoption.

When migrating another directory, update `PILOTS` and the header filter
together. Review the owning commands, include roots, header guards and any
additional exceptions. Separate file moves, formatting and semantic edits so
each can be reviewed independently.
