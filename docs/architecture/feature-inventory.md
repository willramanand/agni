# Feature inventory

> Status — implemented. Reviewed at `dbf72df49`.

`agni capabilities` publishes schema 2.0 from
[features.toml](../../features.toml). The language specification defines
the language. The inventory describes what the toolchain can do.

## Reading a report

Run `agni capabilities --format json` to inspect file and project support
together. Add `--target linux-arm64` to inspect a different profile. Check
`commands` for public verbs, `targets` and `builtin_annotations` for
compilation, and `sources` and `language_server` for project support.
The `formatter` record includes both the invocation and its checking scope.

Successful reports are JSON even without `--format`. Use `--format json`
for machine-readable diagnostics as well. An unknown target exits with
status 1 and diagnostic `E0901`. An extra source operand exits with status 1
and diagnostic `E0005`.

| Field | Meaning |
| --- | --- |
| `schema_version` | Version of the capability report, independent of the diagnostic and command report versions |
| `compiler_version` | Version of the compiler build, including the prototype suffix |
| `language_version` and `syntax_addendum_version` | Identifiers of the draft language and syntax fixture sets |
| `edition` | Language edition. Null while there is no edition selection |
| `minimum_compiler_version` | Required compiler version for the edition. Null while no minimum has been assigned |
| `host` | Build host profile |
| `target_model.name` | Profile selected by the caller, defaulting to the host |
| `features` | Object keyed by feature ID. An absent ID means this inventory makes no claim |

Each feature has a `kind` (language, compiler, tool or std), a `title`
describing its scope, a `status`, a `targets` list, `requires`, `since`
and `limits`. The `since` field identifies the first compiler version
known to support the feature. Null means the history is unknown. Avoid
inferring it from the version of the compiler that answered the query.

A stable feature has positive evidence for the named scope. Limited
means that the report also names a checked restriction. Experimental
means that users should allow for changes. For example, generators
remain experimental pending a comparison of their lowering, frame
layout and cleanup with streams. Unsupported, planned and removed
entries cannot be used. Each limit gives a diagnostic `code` and a
`description`. The limits describe the examples that the inventory
checks. Other programs can encounter additional restrictions.

A `targets` entry of `*` covers all compiler profiles. A named list
restricts the applicable profiles. For native execution, require a
matching host and the host C toolchain. A cross-target object can be
emitted without being runnable on this machine. Check the compiler
target's `native_execution` and the selected `sanitizers` separately.
A tool dependency in `requires` can be missing from an installation.
For example, generating C bindings requires libclang. The inventory checks
simple headers with the default C calling convention on every target.
Other [calling conventions](../manual/17-c-interop.md#other-calling-conventions-extern-abi-fn)
have their own limits. For instance, `sysv64` and `win64` require x86-64.

The `parallel_codegen` entry covers LLVM object emission on every
profile. The test compares two modules compiled with `-j 1` and `-j 2`
using fresh caches. The `native_linking` entry covers executable output
on matching Windows x64 and Linux x64 hosts.

## Editing the inventory

1. Edit a `feature` table. Use `also` only when the IDs share a scope,
   targets, status and evidence. Each ID gets its own wire record.
   `milestone` assigns the feature to a specification goal. The stage
   map lists the compiler passes to inspect and `owner` can name a
   more specific source file. These paths guide maintenance. They do
   not imply separate editor support for each language construct.
2. Add positive evidence and a negative control. A module name selects
   a unique example from the manual, including any grouped files.
   A repository path selects a source file. Names beginning with `@`
   invoke dedicated probes in [test_features.py](../../tests/test_features.py).
   Register each command's positive probe, negative probe and exact code
   together in [the generator](../../scripts/gen_features.py).
   A limited feature needs at least one rejection with a description.
3. Associate diagnostics with the relevant rows. Every active compiler
   error code must appear in the inventory. A negative control must
   produce exactly the specified error code. The mapping also covers
   related diagnostics that other suites exercise. Reserved codes
   remain separate.
4. Run `python -I scripts/gen_features.py` from the repository root and
   commit the updated [embedded data](../../src/language/feature_inventory.inc),
   [README](../../README.md) and
   [specification appendix](../Agni_Language_Spec.md#implementation-status).
   The compiler needs no installed TOML file or generator.
5. Rebuild `agni` and run
   `ctest --test-dir build -R '^features-inventory$' --output-on-failure`.
   The test checks the generated files and the unified report, type-checks
   the selected sources, and exercises tool commands, native execution,
   incremental reuse and cross-target object generation. The manual
   suite separately checks run results. Without libclang, the test checks
   command help and an existing binding. It reports both generation
   probes as skipped and leaves them out of the pass count.
