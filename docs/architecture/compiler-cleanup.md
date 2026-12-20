# Compiler architecture and migration

> Status — accepted. Reviewed at `9e9aa4b95`.

Baseline revision `431577532c19de3199a405c5878f7e0c41b99ccd`.

The unit of review is one ownership boundary. Language acceptance, diagnostics,
the C ABI, on-disk formats and the installed CLI must survive every move.
Future syntax and inference proposals are outside this migration.

The [source map](compiler-sources.csv) records the original path, current
owner, primary destination, platform and baseline Windows targets. Multiple
targets are significant. For a split, add rows for the new files and retain
the original path as provenance. The [compatibility register](compiler-compatibility.md)
identifies names and bytes that must remain readable.

## Host standard and rollout

[Agni C++ Engineering Standard 1.1](../../tests/host/STYLE_GUIDE.md)
supersedes the original Google layout proposal. The guide and its two
companion files live together in the qualification subtree. The two
Markdown hard breaks use backslashes so the file passes the whitespace gate.
The formatter and tidy files retain the supplied bytes.

Use PascalCase `.cpp` and `.hpp` names for new host work, with `#pragma once`
in ordinary headers. Reserve `.h` for C consumers. Older source-map destinations
record the previous plan until each component's path migration. Existing
directory gates continue to check those directories during the transition.
Keep their negative controls until the new checks cover the same consumers.
Do not use a style rewrite to change C exports or persisted field values.

The first production targets qualified under `agni_host_core` are `agni_abi`,
`agni_count` and `agni_json_escape`. Their standalone tests link only the
owning leaf archive (`CallingConventionTests`, `ParseCountTests`,
`JsonEscapeTests`). Shared headers remain usable by C++20 consumers. All 38
first-party C++ compiler and tool targets now compile per target under C++23
with extensions disabled, while `-fno-exceptions -fno-rtti` remains limited to
independently qualified `agni_host_core` leaves. `host-standard` currently
verifies 10 files and 290 enabled `clang-tidy` checks across actual target
flags, file roles, two formatter passes, naming and result-handling fixtures,
header isolation and repeated inclusion. Run it with the toolchain selected by
[the host manifest](../../cmake/HostToolchains.json). The C++23 library probe
requires `__cpp_lib_expected >= 202211L` and exercises all four monadic
operations, including a void result. No source-language changes are involved.

## Starting evidence

The audit snapshot `51d4dab7d33b4bc5a20242086a7a20a0cdf68d1c` precedes the
clean main checkout by 35 commits. Its 252 source entries still exist.
The inventory adds the documentation source text header, qualified-member
rendering, two lint policy files and four lint rule files. Each lint table
keeps its own `.def` filename because an implementation already owns the
corresponding `.inc` name. The Windows manifest is a separate linker input.

| Baseline configuration | File API targets | Compile commands | Identity inputs | CTest entries |
| --- | ---: | ---: | ---: | ---: |
| Windows Release | 83 | 193 | 603 | 330 |
| Windows Debug | 83 | 193 | 603 | 330 |
| Linux Release | 83 | 192 | 601 | 327 |
| Linux Debug | 83 | 192 | 601 | 327 |

The Windows SDK implementation and manifest account for the two platform
inputs. The AWS-LC fixture is built by its vendor test. Both archives have
128 compiler implementations, 118 headers, 13 textual inputs, a configuration
template and the manifest. The source include scan reached `crux.hpp` from
116 implementations, 42 directly. It reached the interner from 117.
Generated includes comprise the formatter C header, identity, configuration,
runtime object table and debugger text. BLAKE3 comes from the vendor tree.

The baseline used CMake 4.2.1 on Windows, Ninja, C++20 and LLVM 23.1.1
at `6dfe1677`. Native Ubuntu under WSL used CMake 3.28.3 and LLVM 23.1.8. The build directories
were outside the source tree. Windows Release used three jobs, Windows Debug
and Linux builds two. These concurrent builds establish correctness only.
The Windows Release install has 296 files and one executable. The separate
native stage check and eight Veyl SDK tests passed against package revision
`f5d469a5eeeff8a5d643e633ea6531b419d5bce2`.

## Build and ownership

```text
agni
  agni_cli_route
  agni_compiler -> crux_codegen, crux_frontend, crux_runtime
  agni_veyl_export -> crux_frontend
  agni_veyl_project -> agni_veyl_symbols, agni_veyl_cache
  crux_tool -> agni_lsp -> agni_veyl_navigation -> agni_veyl_cache
  agni_lsp -> agni_doc, agni_package
  agni_doc -> crux_frontend, agni_protocol
  crux_tool -> agni_formatter_objects -> agni_bootstrap -> agni_compiler
  agni_bootstrap -> agni_veyl_export
  generated formatter archive
agni_llvm -> agni_lowering -> crux_frontend
crux_frontend -> agni_abi, agni_ir, agni_base, agni_platform, crux_blake3
agni-interner-tests -> agni_base
```

Arrows point to dependencies. The formatter edge orders generation and
the CLI link consumes the actual archive. Bootstrap must never depend on
the generated formatter. The imported thread package is the base library's
only link requirement. A base consumer can construct its own interning table
or use the process table through a four-byte handle. A table owns the stable
string storage. IDs and borrowed views belong to that table.

The CMake root states the order of toolchain, runtime, compiler, formatter,
tool, install, identity and test registration. The five modules that affect
the compiler participate in identity. The install rules participate in
release planning. Changing only a test or quality rule must not change the
compiler identity. The split preserved the normalized target graph, compile
commands, install rules, 334 Release and 337 Fast test definitions including
properties. Four additional tests precede the split.

## Boundaries in use

The model owns typed arena allocation, pointer tags, declaration records and
program identity. Use the smallest header defining a value. For example,
the lowering pass includes `model/summary_stale.h` to signal an unavailable
body without including summary storage. Module loading records filesystem
observations in `source/filesystem_probe.h`. The driver resolves native library
demands only after partitioning. Shared record layout and type shape live
under `ir/`, and GPU constraints belong to semantic analysis.

The command router borrows argument views through the synchronous frontend
call. A project request captures the timing origin. A file request retains
partially parsed diagnostic preferences on failure. A stale body summary
unwinds a single attempt before publication. The daemon clears its captured
output and reestablishes request state before retrying once. The next
invocation starts with its own cache policy.

Veyl is bound by the application. Both executables can export a model. Only
the installed CLI builds and deploys projects. A workspace selection retains
validated settings for reachable packages. Editor queries use the published
index and borrowed document snapshots. They can refuse a stale edit without
running the SDK. The graph checks examine both target edges and actual link
libraries. The paired validation runner tests SDK-free behavior separately,
then builds a native SDK from the selected packages and exercises both CLIs.

## Request and syntax boundaries

The command router and daemon both use `RunFileAttempt`. A retry creates a
new `FileSession`. Its diagnostics and progress belong to that attempt.
The daemon's `RequestScope` restores the caller's directory, environment and
streams, including disconnected streams. A failed process-state restoration
retires the worker. A disconnected stream is a valid original state.

| Previous responsibility | Current owner | Independent check |
| --- | --- | --- |
| File flags, information commands, backend selection and cache inputs in one function | `driver/file_request`, `driver/information`, `driver/file_plan`, `driver/build_identity` | `file-request` exercises the installed-tool and bootstrap entry points |
| Link scratch paths and output checks in local lambdas | `driver/link_staging`, `driver/output_guard` | `link-staging`, `file-request`, `l1-4-emit-deps` |
| Separate daemon publication paths for check and build | `driver/warm_recheck` owns temporary leases and rollback. `driver/warm_store` publishes checked programs and any build hashes. | Root, non-root and arena recovery tests |
| Local standard and package caches | `driver/snapshot_plan` owns the snapshots and the index of borrowed package views | Standard and package snapshot round trips, freshness and dependency edits |
| COFF memoization embedded in file execution | `driver/coff_cache` manages successful inspections and daemon eviction | Windows shared-dependency and incremental linking tests |
| Combined object writing and instruction encoding | [Fast x64](fast-x64.md) separates object layout, calling conventions and emission | `fast-x64-contract`, LLVM comparisons and mixed CGU fallback |
| Nested project compilation and runner closures | `cli/project_build`, `cli/test_command`, `cli/program_run` and `cli/package_command` | `project-dispatch`, project and C++ artifact tests |
| Single parser implementation | Syntax entry, lexer, cursor, declarations, expressions, statements, annotations and types | `type-parser`, diagnostic and language inventories, AST codec |
| Implicit owner substitution state and ad hoc phase iteration | Scoped owner rewrites under `sema/generics` and unit selection under `sema/passes` | Signature, declaration index, interface and phase visit tests |
| Duplicate build ID consumers | `driver/identity_record` defines one build constant and the retained executable section | [Build identity](build-identity.md), executable reader and daemon worker tests |
| Validation, code generation and storage in one attempt | `driver/artifact_validation` checks the store and required products. `driver/emit_batch` joins the workers before `driver/artifact_publication` publishes completed objects. | `cgu-artifacts`, incremental, interrupted build and stale object checks |
| Linker arguments and product placement inside the file compiler | `driver/link_runtime`, `driver/shared_dependencies`, `driver/link_inputs`, `driver/native_command` and `driver/link_publication` | Link line, debug output, shared library, notices and cache hit tests |
| Daemon syntax payload inside cache management | The `agni_syntax_codec` library owns the version 6 reader and writer. The test target owns the equivalence predicate. | `syntax-codec-wire` and malformed input coverage |
| LLVM contexts and target reuse | [LLVM backend](llvm-backend.md) owns the sink, module sections, emission and target leases | `llvm-emission`, `llvm-sink-resources`, sink comparison shards |
| Filesystem observations scattered across source owners | `source/source_origin.h` keeps metadata with the observed revision. The platform layer supplies the file stat. | `incremental-recheck` verifies that replacing the source drops its previous disk stamp. |
| Per-body environment reads and thread-local run counters | The check captures diagnostic settings and worker policy. Each invocation reports its own run statistics. | `semantic-options`, `worker-contract` and serial versus parallel body comparisons |
| Cross-unit decisions inside lowering | `agni_partition_policy` supplies visibility and copy decisions to both lowering and cache keys. The driver chooses instance placement for planning and replay. | Cross-unit tests linked to the policy and base targets, plus transitive graph checks |
| Calling convention names in target configuration | `agni_abi` owns the spelling and representation. The target maps it to native conventions. | `calling-convention`, type parser, C header round trip and snapshot wire tests |
| Incremental coordination in the checker | `analysis/BodyRecheck.cpp` schedules semantic and borrow passes. Borrowed counters and the observation sink belong to the current request. | `pass-reporting`, `incremental-recheck` and cancellation after semantic scope exit |
| Frame layout in the async transform | `sema/types/FrameLayout.cpp` invalidates by-value parents and remeasures completed operations for the transform and specialization. | `frame-layout` exercises a duplicate frame and its enclosing record. |
| Text, import and definition handling in lowering | `agni_lowering` owns source paths, text emission, callee resolution and definition draining. Each code generation unit owns its copy budget. | `lowering-unit` checks private imports, source remapping, byte cutoffs and stale-summary unwinding. |

The source plan owns the graph borrowed by the no-op request. Keep that plan
alive through emission and publication. Resolve native CPU details only on a
miss. Preserve the existing runtime, link and input-manifest identity domains.
See [control signals](compiler-outcomes.md) for recovery and cleanup ownership.

The file attempt owns the output lock. After emission, publish stored objects
before linking, keeping staged paths if storage fails. Record the executable
before its rename. Write build metadata, object records, requested headers
and summaries before the input manifest. Release staging before releasing
the lock. The daemon may then keep the fingerprints and source digests.
If a body was skipped and the required object misses, unwind and retry the
entire attempt without summaries before writing anything from that attempt.

## Verification checkpoints

These are intermediate results. Repeat the affected checks after integration.

| Revision or change | Evidence | Scope |
| --- | --- | --- |
| Baseline | 274 Linux Release selections and 26 Debug selections passed after environment corrections | Selected suites only. Windows vendor reproduction reached its 1,200-second limit on the unchanged compiler. |
| Generator | Both architecture tables matched the corrected producer with Windows LLVM 23.1.1 | 4,809 x64 and 2,531 AArch64 entries |
| Foundations | 37 Windows and 38 Linux focused tests passed | Release, including stage install, bootstrap consumers, ABI, layer and borrowing checks |
| Veyl split | 49 Linux focused tests passed. The 11 SDK tests passed on Windows and Linux with each build and installed binary. | Windows package revision above and Linux SDK 0.5.1. The first Linux SDK run used the wrong output directory. Rerun against the SDK root under `work/veyl-sdk`. |
| Model extraction | 106 layout and trait comparisons matched on each host. 72 headers passed double inclusion in isolation. | Structural checks only |
| File requests | 1,181 literal values preserved across extraction. Eight malformed requests checked at both baseline entry points. | The request captures early diagnostic settings and preserves original validation order. |
| Driver | Linux passed 74 focused tests at `f3a180965`. Windows passed 72 of 73 at `96133ea72` and the isolated formatter rerun passed. | Windows exceeded a 60-second subprocess limit during concurrent work. |
| Parser | Linux comparisons matched all 37 original probe lines and 14 scan lines. Recovery checks matched 97 lines and 30 scan counts. | The separate AST codec test needed a direct layout include after the split. |
| Parser, checker and codec at `966e5592e` | Linux passed 81 focused tests. Windows passed 80 and the isolated formatter rerun passed with two workers. | Release. Keep subprocess concurrency bounded under load. |
| Intrinsic dispatch | 936 differential records matched including result types, casts, diagnostics and budget charges. | A regression test caught 18 rejected calls where array interning had moved past the arity check. Restoring the original order fixed the discrepancy. |
| [Borrowing](borrow-analysis.md) | 300 Linux programs, 2,474 bodies. The audit matched decisions, work and diagnostics across 77 accepted and 223 rejected programs. | Scratch comparison with the original implementation. |
| Fast x64 | 22 Linux programs compared with LLVM. The focused emitter checks also exercised variadics, fallback, debug lines and incremental backend changes. | The Windows style pilot covered 36 backend and test files. Integrated application tests remain pending. |
| Registry at `1e2f1db4e` | Windows Release configured 603 tracked compiler files, 124 targets, 397 commands and 926 identity inputs. | Source checks found 579 inputs, 41 owners, 3,043 edges and 50 explicit migration exceptions. Verify resolved dependencies after building. |
| Output protection | Both Windows entry points previously replaced an embedded asset with a depfile. The corrected scratch builds preserved it, an imported file and its hard link. | A distinct existing file of equal size remained writable. Repeat after integration. |
| C++ project cache | The project probe added a second C++ marker to the sanitizer key. The file compiler already records linkage independently. | Affected Windows and Linux tests reproduced the missed hit and missing sidecar. Focused relinks passed after removing the extra marker. |
| Integrated Windows build at `92a539eca` | 616 tracked files, 126 targets, 408 commands, 939 identity inputs. All 317 compiler objects reconciled. | 592 inputs, 41 owners, 3,139 edges, 50 exceptions. The slow borrowing comparison passed. |
| Linux IR comparison | Six of eight shards passed at `bcdb604ac`. Both failed shards passed at `81d06e833`. | Shard 3 exposed a no-source diagnostic fixture and a separate build failure before IR injection. The latter passed in isolation on the original binary. Shard 5 exposed a missing cell diagnostic hint. Repeat the complete set on the final build. |
| Source graph at `cf75ef87f` | Windows Release configured 772 tracked files, 148 targets, 495 commands and 1,092 identity inputs. All 14 graph and five layer fixtures passed. | 745 inputs, 42 owners, 4,047 edges and 45 exceptions. Configuration only. |
| Baseline corrections | Restored the `Cell.get` diagnostic hint, split project and file routing checks, and included the console helper in the exact Windows symbol set. | The Windows HTTP redirect, string differential and TCP cancellation cases passed isolated reruns. The cancellation case originally took 286 ms against a 50 ms bound. Keep the original bound. |
| Windows focused runs | All 39 selections passed at `92a539eca`. All 41 passed at `b1b9f931f`. | The latter reconciled 376 compiler objects, 743 tracked files, 143 targets, 478 commands and 1,064 identity inputs. Neither run covers the later daemon or package moves. |
| Linux follow-up at `81d06e833` | All 25 selections passed, including the two IR reruns above. | Repeat with the latest driver and package changes. |
| Package resolution | Split manifest reading, source traversal, lock storage, fresh resolution and locked resolution into `src/package`. | Compare cyclic feature activation, diagnostic text, fresh and offline graphs, source plans and file ownership in `package-resolution`. Callers include the specific package contracts they consume. The source loader reads `source/package_plan.h`. |
| Host input bounds | The Windows Release regression test reproduced a wrap to zero for a test override one above the maximum size. The corrected reader passed the same test. | The platform library now owns shared input limits. Source parsing retains its own representation bounds. |
| Source graph at `0ff498097` | 877 inputs, 42 owners, 4,977 edges and 43 migration exceptions. | Source check only. The Windows build at `8225304ff` precedes the latest semantic extractions. |
| Linux Release at `854ada5db` | All 38 selected tests and three daemon parity tests passed. The compiler, bootstrap and installed tool matched the generated 73-byte identity record. | 916 tracked compiler files, 162 targets, 581 compile commands, 1,232 identity inputs and 462 reconciled compiler objects. |
| Windows Release at `bcdb604ac` | 101 of 103 selections passed. IR sink shards 3 and 5 failed on the diagnostics-version request and the Cell rejection fixture. | The corrected shards passed on Linux at `81d06e833`. Repeat both on Windows. |
| Windows Release package target | The isolated build exposed missing filesystem qualifications in the COFF, document and lock readers. The rebuilt `package-resolution` test passed with both corrections. | The package executable links independently of editor and backend code. |
| Dependency policy at `9b4191a4e` | 981 inputs, 42 owners, 5,564 edges and 22 migration exceptions. | All 16 graph tests and seven layer tests passed. The complete build and timing matrix remains open. |
| Linux Release at `3e5940639` | 51 selected tests and three daemon tests passed. | The installed CLI, compiler and bootstrap had the same 73-byte identity. |
| Linux C import checkpoint | `c7967a62e` plus the async instance caller from `21bf1c6d0`, formatter callback from `348f7610e` and POSIX reader from `2d948e3f0`. The graph reconciled 557 compiler objects. | 90 of 91 selected tests passed on the first run. The missing editor dependencies matched the baseline lockfiles. Direct editor checks and the skipped grammar test then passed. Three daemon parity tests passed. All three identity records matched. |
| Host pilot at `64ad9c7e1` | Windows 23.1.1 and Linux 23.1.8 both passed nine fixtures, four checked files and the same 290 enabled tidy checks. | Linux syntax checks covered all 44 changed translation units since `21bf1c6d0`. This is separate from full link verification. |
| Include boundaries at `bd3f67c8f` | 1,133 inputs, 43 owners and 6,921 include edges. No temporary exemptions remain. | The gate rejects per-file exceptions. Reconcile Ninja dependencies after every full build. |
| Monolith breakup and C++23 targets at `c0fd8c8c4` | Split `checker.cpp` (21,938 to 756 lines, isolating worker scheduling last), `bind_c.cc` (5,080 to 704), `lint.cpp` (4,100 to 594), `lowering/expressions.cpp` (3,098 to 482), `capability_graph.cpp` (2,788 to 366), `lsp` navigation/completion/actions/documents, `borrow/{pinning,evaluate}`, `cache/snapshot` codecs, `ir/builder`, `const_eval`, `syntax/declarations`, `git_source`. Converted `agni_markdown` and `agni_protocol` internal parsing to explicit outcomes and fixed `backed_enum_ranges` `constant_initializer` state restoration under serial vs parallel threads. Qualified all 38 first-party C++ targets per target for C++23. | Windows Release built 945/945 actions (687 objects reconciled) and passed 140 of 142 selections (`editor-grammars` skipped for missing local `tree-sitter.exe`; `ir-sink-equivalence-3` passed 187/188 subtests with `test_http_shutdown_latency` at 7.2 ms vs 5 ms under active host load; `ir-sink-equivalence-5` passed). Linux Release built 966/966 actions (686 objects reconciled), matched 73-byte `.cruxid` across `agni`, `agni_bootstrap` and installed `agni`, passed 107/107 selections and 3/3 daemon parity tests. |
| Host-core expansion and final monolith splits at `9e9aa4b95` | Promoted `agni_json_escape` into `agni_host_core` (10 files, 290 tidy checks, 10/10 `test_host_standard` guards, 25/25 `test_compiler_graph`, 11/11 `test_lang_item_inventory`, 1,328/1,328 valid CSV rows). Finished subdividing `daemon.cpp` (537 lines), `registry_source.cpp` (512), `async_transform.cpp` (166), `syntax/expressions.cc` (461), `borrow/cfg.cc` (217), `cache/snapshot/hydrate.cc` (492), `cache/cgu_keys.cc` (648) and large `sema/check` units. Zero `crux.hpp` includes remain in `src/`. | Windows Release (`1,363` files, `232` targets, `884` commands, `1,674` identity inputs, `711` reconciled objects, `296` installed files, staged install verified, 73-byte `.cruxid` matched across `agni.exe`, `agni_bootstrap.exe` and installed `bin/agni.exe`) passed 43/43 executed Wave E suites (`veyl-project` skipped without SDK). Linux Release (`1,363` files, `232` targets, `883` commands, `1,672` identity inputs, `710` reconciled objects, 73-byte `.cruxid` matched across all three binaries) passed 113/113 executed suites (`veyl-project` skipped without SDK) and 3/3 daemon parity tests. |

The archived Windows baseline also timed out on vendor curl, ngtcp2,
bindings and project shard 2. Conformance shard 2 found the stale architecture table described
above. An unlabelled build benchmark started in the baseline selection and
was stopped. Exclude `bench-builds` explicitly from functional runs.

The Linux dependency scan immediately before and after model extraction used
the same production command selection. The old umbrella reached 110 units.
The program header reaches 76. Arena dependencies dropped from 110 to 87,
and source-file dependencies from 111 to 85. This measures rebuild exposure.
Paired wall-clock samples are pending a quiet host.

## Migration gates

| Wave | Status | Owner and destination | Exit checks and principal risk |
| --- | --- | --- | --- |
| 0 | Partial | Build and release, source map | Both platforms, install, runtime, test and timing baselines. Distinguish environment errors from product differences. |
| 1 | Partial | Quality, scripts and tests | Mixed layout, generated inputs, negative guards, generator freshness. Reject empty discovery. |
| 2 | Partial | Build and base, CMake and interner | Header isolation, style, compiler identity, arena and bootstrap. Check consumer counts. |
| 3 | Partial | Source, diagnostics, model and platform | Retain source lifetimes and IDs. Compare dependency closure and rebuild fan-out. |
| 4 | Partial | Built-in Veyl integration | Link core alone. Compare model bytes, UI edits, navigation and both SDK modes. |
| 5 | Partial | CLI, driver, package and daemon | Typed requests, lock ownership, retries, cancellation, publication and cleanup. |
| 6 | Partial | Syntax, semantics, borrow, analysis, scheduling | Compare success and error surfaces, incremental facts, dense and sparse results. Move workers last. |
| 7 | Partial | Storage, layout, specialization, lowering, backends and link | Preserve golden formats, debugger behavior and ABI. Compare fast x64 and LLVM. |
| 8 | Partial | Compiler maintainers | Per-file exemptions retired. Finish the host profile rollout, review control signals, run the complete matrix and paired timings. |

Isolate a regression to its move, formatting, naming or extraction commit.
Revert only that group and its dependent registrations. Preserve the
failure, original fixtures and the previous working identity inputs.

## Reproduction

Request CMake's File API before configuring. Use the matching native toolchain
environment and an empty out-of-tree Ninja build. For each configuration
capture the test inventory, compile database, graph, installation manifest,
test output and skipped cases separately.

```sh
mkdir -p "$build/.cmake/api/v1/query"
touch "$build/.cmake/api/v1/query/codemodel-v2"
cmake -S . -B "$build" -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
python3 -IB scripts/check_compiler_graph.py --build-dir "$build" --config Release --report "$build/graph.json"
cmake --build "$build" --parallel 2
cmake --build "$build" --target host-standard
python3 -IB scripts/check_compiler_layers.py --build-dir "$build" --config Release --report "$build/layers.json"
ctest --test-dir "$build" --show-only=json-v1 > "$build/inventory.json"
ctest --test-dir "$build" --no-tests=error --output-on-failure --output-junit "$build/results.xml"
python3 -IB scripts/stage_install.py cmake "$build" "$build/stage" --config Release --native
```

Use a full Git history for grammar and rationale pins. The jobs package and
a matching native Veyl SDK are separate test inputs. Keep SDK-free runs
separate from SDK-backed runs. Measure host rebuilds separately from Agni
workloads. Alternate baseline and candidate after warm-up, record at least
five pairs with median and spread, compare with baseline noise and inspect
cache and backend decisions before attributing a timing change.
