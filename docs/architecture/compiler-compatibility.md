# Compiler compatibility register

> Status — proposed. Reviewed at `f101c9f30`.

Agni is the installed compiler, formatter, project tool and language server.
The [installation and naming guide](agni-naming-sweep.md) defines user-facing
names. This register records why older spellings remain in the compiler and
which owners must review a change. The checks below are verification requirements.
They do not report a test run or authorize a format change.

## Scope and audit

At the reviewed revision, 253 of 261 tracked files under `src/` contain
9,882 case-insensitive matches for `crux`. The two generated architecture
tables account for 7,344, leaving 2,538 elsewhere. The earlier review at
`51d4dab7d` counted 9,868 under `src/`. The current split CMake modules
contain 587 matches. The root list contains none. These counts include
comments, literals and repeated macro expansions.

Reproduce the inventory from a checkout with the reviewed revision.

```sh
git ls-tree -r --name-only f101c9f30 -- src | wc -l
git grep -Iil crux f101c9f30 -- src | wc -l
git grep -Iio crux f101c9f30 -- src | wc -l
git grep -Iio crux f101c9f30 -- 'src/codegen/arch_intrinsics*.inc' | wc -l
git grep -Iio crux f101c9f30 -- cmake | wc -l
```

Review each changed spelling by its use. A family such as `crux_fn_` covers
the named producer and its consumers only. Check new literals, C linkage,
generated files and split character arrays separately. Follow moves in the
[source map](compiler-sources.csv). For a new exception, record the spelling,
producer, consumer, owner, reason, test and retirement condition here.

## Private names and coupled tooling

| Owner and examples | Why it remains | Change condition and checks |
|---|---|---|
| Compiler maintainers · `namespace crux`, `crux::project`, `crux::lowering`, `std::hash<crux::InternedString>` | Host declarations, definitions and specializations share one namespace. | Move the outer namespace together with forward declarations, generated code and tests. Rebuild every host target. Run `arena-interner`, `type-parser` and the compiler graph audit. |
| Target and binding maintainers · `row.crux` in `src/target.cpp`, `AgniName` in `src/ffi/bind_c/bind_c.cc` | Private identifiers describe language names. | Rename by symbol and preserve returned spellings and generated declarations. Check `target-model` and C binding fixtures. |
| Source maintainers · `CRUX_UTF8_H`, `CruxUtf8Scalar`, `crux_utf8_decode` in `src/utf8.h` | The C-compatible header provides static inline helpers to C++ source, tools and fuzz tests. | Update callers together. Check `utf8-core`, `utf8-oracle` and `fuzz-replay-utf8`. |
| Build maintainers · `crux_frontend`, `crux_codegen`, `crux_tool`, `crux-type-tests` in `cmake/` | Targets appear in build commands, the source map and test registration. | Update target references, scripts and metadata together. Preserve `agni`, private `agni_bootstrap` and formatter ordering. Compare file API links, CTest names and installed files. |
| Build maintainers · `CRUX_LINK_ARGUMENTS`, `CRUX_BUILD_ID`, `crux-link-input.o`, `@crux_link_output@` | The configure template, link probe, build ID generator and C++ consumers agree on substitutions. | Change both sides together. Check clean and repeated builds, `build-id`, `build-id-inputs` and final link commands. Preserve identity bytes below. |
| Generator maintainers · `CRUX_ARCH_ROW`, `CRUX_ARCH_IMM_ROW`, `crux::inventory` | `scripts/gen_arch_intrinsics.py` and `scripts/gen_features.py` own generated tables and declarations. | Update producers and consumers, regenerate twice and require a clean second diff. Run `arch-generator-schema`, `arch-table` and `features-inventory`. |
| Editor and documentation maintainers · `__crux_probe_slot`, `__crux_probe`, `CRUXDOCLINK`, `window.CRUX_SEARCH`, `crux-search`, `crux-results` | Completion inserts synthetic source. The HTML writer, CSS, JavaScript and search harness share names. | Change each producer with its consumers. Check completion, `lsp-incremental`, `doc-site` and search behavior on regenerated output. |

## Names that protect existing behavior

| Owner and location | Contract | Change condition and checks |
|---|---|---|
| CLI and projects · `src/driver/file_request.cc`, `src/package/paths.cc`, `src/cli/product_publication.cc` | Reject `.cx` input, recognize old `crux.toml`, protect `crux.toml`, `crux.lock` and `.crux` from output collisions. Preserve the reserved `crux` package root. | Retain until a separate migration policy replaces these protections. Run `agni-migration` and project tests for valid and rejected inputs. |
| Lint maintainers · `src/checker.cpp`, `src/lint.cpp` | Recognition of `crux:allow` in exception checks prevents old directives from silently changing policy. The documented directive is `agni:allow`. | Preserve acceptance and rejection outcomes. Check `as04-lint-and-fix`, `lint-restrictions` and deprecation cases. |
| Host tools · `scripts/check_cpp.py`, `tests/ctest_shard.py`, `.githooks/pre-push` | `CRUX_TIDY_JOBS`, `CRUX_TEST_SHARD` and `CAIRN_PREPUSH_FULL` still control developer tools. | Migrate callers and document precedence before retiring any setting. Run `check-cpp-tests` and shard selection tests. |
| Driver · `agni_env` in `src/file_system.cpp` | Lookup uses `AGNI_` only. Older comments about `CRUX_PRIORITY`, `CRUX_STD_CACHE`, `CRUX_STD_SNAPSHOT` and `CRUX_MAX_GLOBAL_JOBS` describe obsolete fallbacks. | Correct comments independently. Keep old settings ineffective and verify with `agni-migration` and explicit old-only environment fixtures. |
| Registry and process maintainers · `src/process_capture.cpp`, `src/registry_source.cpp`, `src/upgrade.cpp` | Child process filters cover both `AGNI_REGISTRY_TOKEN` and `CRUX_REGISTRY_TOKEN`. Registry file filtering also excludes `.crux`. | Retain both filters. Verify child environments with dummy values on Windows and POSIX, and run `registry-cli` and `agni-upgrade`. |
| Distribution · `cmake/Install.cmake`, `src/upgrade.cpp`, `src/natvis.cpp` | `share/agni/debug/` ships `crux.natvis`, `crux_gdb.py` and `crux_lldb.py`. Natvis uses `crux:enums`. Upgrade checks old `crux` and `cruxc` binaries before removal. | Coordinate packaging, debugger readers, upgrade and documentation. Run `stage-install`, `agni-upgrade`, `debug-info-natvis` and debugger formatter tests. |

## Binary and generated contracts

Keep these names through structural work. A later transition needs an explicit
compatibility plan and verification with previous consumers.

| Owner and producer | Consumers and exact examples | Verification before any transition |
|---|---|---|
| Compiler identity · `src/driver/identity_record.cc` and `cmake/ToolTargets.cmake` | `src/compiler_identity.cpp` reads section `.cruxid` with signature `CRUXID01`. The Windows linker retains `crux_compiler_identity`. The context prefix is `crux-build-id-2`. | Inspect PE and ELF records. Verify the digest changes for compiler inputs, remains stable on a no-op and invalidates stale workers. See [build identity](build-identity.md). |
| Runtime and lowering · `runtime/panic.c`, `runtime/math.cpp`, `runtime/cpu.c` | LLVM and fast x64 reference `crux_allocate`, `crux_deallocate`, `crux_panic`, `crux_math_`, `crux_cpu_features` and `crux_rt_`. The driver exports `crux_rt_bind_host` for host binding. | Compare symbols of runtime objects and exports of linked libraries on both platforms. Run `runtime-embed`, `math-archive`, `c-abi-twins` and backend comparisons. |
| Checker and code generation · `src/checker.cpp`, `src/codegen/instances.cpp` | `crux_fn_`, `crux_fn_p_`, `crux_vt$` and thunk names connect generated objects, lookup and symbolization. `main` and runtime `crux_*` names have reservation checks. | Test duplicate and reserved C names, cross-object linking, symbolization and emitted IR. Preserve existing vendor exceptions. |
| IR and debug information · `src/lowering/types.cpp`, `src/lowering/debug_types.cpp` | `crux_user_` identifies named IR types. `crux.optional.tag` and `crux.result.tag` distinguish debugger type records. | Check both sinks, quoted generic names, emitted IR, `debug-info-names` and debugger views before changing labels. |
| C header generation · `src/ffi/c_header.cc` | Generated consumers rely on `_CRUX_ABI_` plus the declaration fingerprint, `_crux_abi_ref`, `crux_f32x4` and `CRUX_SIMD_` guards. | Run `c-header`, `c-header-roundtrip` and mixed header/library link tests, including rejection of mismatched declarations. |
| Runtime reports · `runtime/panic.c` | `src/project_symbolize.cpp` reads `crux-trace build-id=` and `crux-frame `. Tests read `crux.alloc`, `crux.free` and `crux.drop`. The project runner sends `--crux-test-list` and `--crux-test-run`. | Replay existing traces, run `fuzz-replay-symbolize` and check test listing, indexed execution and resource events. |

## Stored records and protocols

Preserve each literal, field order and validation rule. A future format change
must define a reader migration or a deliberate cache miss. The magic values
below include two trailing zero bytes. Versions refer to the reviewed revision.

| Owner and producer | Contract | Verification |
|---|---|---|
| Daemon · `src/daemon.hpp`, `src/daemon.cpp` | `CLXD01`, protocol 2, 20-byte frame header. Requests carry the expected build ID. | Test daemon on/off parity, stale worker refusal and invalid frames. |
| Syntax cache · `src/ast_codec.hpp`, `src/ast_codec.cpp` | `CLXA01`, codec 6. Encoded AST bytes are independent of the daemon frame version. | Run the codec self-test and `l0-4-daemon-ast` with invalid and truncated records. |
| Snapshot maintainers · `src/cache/snapshot/snapshot_store.h`, `src/cache/snapshot/package_store.h`, `src/cache/snapshot/format.h` | `std.cxmod` uses `CXMD01` version 23. Package `.cxpkgmod` uses `CXPK01` version 11. Keep distinct `crux-std-cxmod-` and `crux-pkg-cxpkgmod-` domains. | Run `std-snapshot-threads`, `l4-9-pkg-snapshot` and cold/warm parity checks. |
| Incremental compilation · `src/summary.cpp`, `src/build_cache.cpp`, `src/verify_incremental.cpp` | Keep `crux-summary-3` through `crux-summary-5`, `crux-cgu-manifest 4`, `crux-cgu-22`, `crux-input-manifest 1`, `crux-build-record-1` and their associated domains. | Run `fuzz-replay-summary`, `l4-2b-partition-memo`, `l4-3-instance-verdict-cache` and `incremental-fuzz-smoke`. Compare clean output with reused output. |
| Object and link reuse · `src/stdlib_cache.cpp`, `src/noop.cpp`, `src/driver/artifact_validation.cc`, `src/link/metadata.cc` | `crux-std-obj-1`, `crux-cache-5`, `crux-link-7` and `crux-dev-deps-3` distinguish products and link contexts. | Check no-op builds, edits, shared dependencies and relinking against clean output for each backend. |
| Project and package storage · `src/git_source.cpp`, `src/registry_source.cpp`, `src/c_source.cpp` | The Git and registry producers share `crux-git-tree-1`. C object records use `crux-cobj-2`. Existing lock and cache consumers distinguish these bytes. | Check identical tree records across producers, locked projects and C-source rebuild behavior. |

Historical repository URLs in the [decision ledger](../ledger.md) remain
pinned. Preserve old benchmark keys read by `scripts/benchmark_runtime.py`
and the sibling checkout lookup for `clynx-packages` in `tests/package_plan.py`
until their readers and fixtures migrate. Treat ordinary identifiers such as
`frame.cx` separately from file extensions. Run `doc-rationale` and
`doc-links` after documentation edits.
