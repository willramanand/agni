# Historical design records

Comments use references such as `history.md#async` for records kept in Git history. Find that
name below to open the design in the last revision before documentation
consolidation. The links point to that revision even when a later document
uses the same file name. A section number following a reference belongs to
the historical document.

For current rules see the [language specification](Agni_Language_Spec.md)
and [manual](manual/README.md). For a specific decision use the
[decision index](ledger.md). To read a record in a full clone, copy the
path after the revision in its link and run
`git show b31ab6d2dc:<path>`.

**Reading architecture documents**

Architecture documents state their status and the revision used to check
that status. Proposed designs can still change. Accepted plans record a
decision and can have unfinished work. Implemented designs describe work
present in the reviewed tree. Superseded drafts point to their successors.
Historical reports preserve the original observations and measurements.
Their evidence can refer to an earlier revision named in the report.

## 2026-11-19-p1c-cache-security

[Review of cache identity and input manifests](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/audits/2026-11-19-p1c-cache-security.md#L1)

## 2026-11-20-r4a-borrow-security

[Review of the borrow engine and overlapping accesses](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/audits/2026-11-20-r4a-borrow-security.md#L1)

## 2026-11-21-h1-security

[Review of panic traces and symbolization](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/audits/2026-11-21-h1-security.md#L1)

## 2026-11-21-r1d-security

[Review of 128-bit arithmetic](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/audits/2026-11-21-r1d-security.md#L1)

## 2026-11-21-r2-security

[Review of text handling and Unicode validation](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/audits/2026-11-21-r2-security.md#L1)

## aggregate-memory

[Storage and passing of aggregate values](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/aggregate-memory.md#L1)

## async

[Original R9 operation, poll and reactor interfaces](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/async.md#L1)

See the [later async design](architecture/async.md).

## borrow-sparse

[Sparse borrow analysis, comparison with dense analysis and scaling](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-sparse.md#L1)

## borrow-stopgap

[Earlier borrow-checker limits and calibration workloads](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/borrow-stopgap.md#L1)

## brief

[Historical development and review process](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/agents/brief.md#L1)

## codegen-control

[Calling conventions, visibility and code generation attributes](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/codegen-control.md#L1)

## collections-r5c

[Generic collections, slice algorithms and iteration](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/collections-r5c.md#L1)

## concurrency

[Threads, scoped jobs, synchronization and standard output locking](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/concurrency.md#L1)

## core-ergonomics

[Ranges, slicing, embedded files, tests and patterns](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/core-ergonomics.md#L1)

## crux-doc

[Documentation comments, examples, Markdown and static API sites](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-doc.md#L1)

## crux-fmt-s1

[Formatter implementation and equivalence checks](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/crux-fmt-s1.md#L1)

## crux_editor_tooling_requirements

[Scope of the first editor milestones](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/spec/Crux_Editor_Tooling_Requirements.md#L1)

## crux_rename_update

[Project and toolchain rename](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/spec/Crux_Rename_Update.md#L1)

## debug-sanitizers

[Debug information, stack traces and sanitizer profiles](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/debug-sanitizers.md#L1)

## docs-consolidation

[Specification consolidation and document checks](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/docs-consolidation.md#L1)

## editor-r3d

[Completion, navigation and editor feedback](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-r3d.md#L1)

## editor-tooling-r3

[Syntax recovery, incremental analysis and workspaces](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/editor-tooling-r3.md#L1)

## fast-builds

[Early build budgets and measurements](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds.md#L1)

## fast-builds-p1b-capi-audit

[LLVM C interface audit and IR writer constraints](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p1b-capi-audit.md#L1)

## fast-builds-p1b-plan

[Moving LLVM into the compiler process](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/archive/fast-builds-p1b-plan.md#L1)

## fast-builds-p2

[Incremental compilation, parallel analysis and optimized code generation](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/fast-builds-p2.md#L1)

## formatting

[Source formatting and brace rules](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/FORMATTING.md#L1)

## friction-log

[Language and library issues found in example programs](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/friction-log.md#L1)

## frontend-crux

[Retired experimental frontend and its comparison with the C++ frontend](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/frontend-crux.md#L1)

## game-ergonomics

[Interior mutability and field-scoped receiver experiments](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/game-ergonomics.md#L1)

## gate-speed-t1

[Test scheduling, performance budgets and nightly runs](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/gate-speed-t1.md#L1)

## generics-borrowing

[Generic borrowing rules, examples and adversarial cases](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/generics-borrowing.md#L1)

## hardening-debt

[Historical list of deferred fixes and limitations](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/hardening-debt.md#L1)

## hx1-hardening

[First hardening pass and verification plan](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/hx1-hardening.md#L1)

## int128

[Integer representation and arithmetic for 128-bit types](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/int128.md#L1)

## layout-control

[Record, union, bitfield and GPU layout](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/layout-control.md#L1)

## library-output

[Building libraries and generating C headers](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/library-output.md#L1)

## lsp

[Language server capabilities, limits and position encoding](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/LSP.md#L1)

See the [manual chapter on the toolchain](manual/02-toolchain.md).

## manual

[Manual site generation and documentation tests](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/manual.md#L1)

See the [manual](manual/README.md).

## memory-model

[Atomic operations, shared state and static initialization](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/memory-model.md#L1)

## native-interop

[Native calling conventions, binding overlays and COM](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/native-interop.md#L1)

See the [manual chapter on native interop](manual/25-native-interop.md).

## packages

[Package resolution and C dependency configuration](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/packages.md#L1)

## performance

[Build, runtime and compiler benchmark measurements](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/PERFORMANCE.md#L1)

## r4-foundations

[Control flow, generics, interfaces and borrow checking](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-foundations.md#L1)

## r4-rhift-spec-notes

[Container stores and borrow rules motivated by Rhift](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r4-rhift-spec-notes.md#L1)

## r5-alloc-collections

[Allocators, ownership, collections and text](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r5-alloc-collections.md#L1)

## r6a-os-interop

[Operating system services, C imports and string views](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/r6a-os-interop.md#L1)

## raw-memory

[Pointer operations, raw memory and unsafe checks](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/raw-memory.md#L1)

## rhift-language-needs

[Flags, test support, reflection and constant evaluation](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/rhift-language-needs.md#L1)

## sa12-store-loans

[Tracking loans stored through mutable parameters](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/sa12-store-loans.md#L1)

## simd

[Vector semantics, platform intrinsics and numerical operations](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simd.md#L1)

## simplicity-review

[Review of language features and their alternatives](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/simplicity-review.md#L1)

## std-json

[Original JSON parser, document model, writer and typed decoding](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-json.md#L1)

See the [current format designs](architecture/data-formats.md).

## std-organization

[Standard library module boundaries](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/std-organization.md#L1)

## string-format

[Interpolation, raw strings and formatting handlers](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/string-format.md#L1)

## toolchain

[Compiler commands, manifests, caches and reports](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/TOOLCHAIN.md#L1)

See the [manual chapter on the toolchain](manual/02-toolchain.md).

## typed-ir-builder

[Typed IR construction and backend diagnostics](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/typed-ir-builder.md#L1)

## user-annotations

[Annotations and compile-time field iteration](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/user-annotations.md#L1)

## variadics

[Packing variadic arguments into borrowed slices](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/variadics.md#L1)

## vendored-c

[Building, renaming and linking vendored C libraries](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vendored-c.md#L1)

## vortex-mid-gaps

[File watching, signals, crash handling and foreign thread integration](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-mid-gaps.md#L1)

## vortex-net-crypto

[Networking, cryptography and compression library integration](https://github.com/willramanand/crux/blob/b31ab6d2dc5c88c4039e6ffc43aa99b6863ccde5/docs/architecture/vortex-net-crypto.md#L1)
