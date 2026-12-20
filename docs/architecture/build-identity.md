# L1.1 — Agni build identity

> Status — implemented. Reviewed at `89336185a`.
> Measurements below refer to the original two-tool implementation.

The input collector, executable marker, no-op context and daemon protocol are
implemented. The [Windows timing follow-up](#windows-timing-follow-up) covers clean,
edited and unchanged builds. No language changes.
This replaces the two-stage proposal in [the performance audit, §5](lang-review/06-build-perf-architecture.md).
See [the L roadmap](language-simplification-roadmap.md) for dependencies.

## What must hold

Build the `agni` target. The install rule places one executable in `bin` (`agni.exe` on Windows).
The executable runs both standalone and package commands. The `agni_compiler` object
library also feeds `agni_bootstrap`, a build-only target that compiles the formatter in
`tools/fmt-cx`. The final executable links that formatter as a static archive.
The bootstrap stays in the build tree.

The SHA-256 build ID covers the repository inputs and effective build configuration.
Repeating an unchanged build must leave the generated header untouched. Only `src/driver/identity_record.cc` consumes the generated header. It defines
`kCompilerBuildId` and the retained executable record from the same
`CRUX_BUILD_ID` value. Standard library summaries, code generation, link identity
and resident worker checks use the shared constant. A worker with a different ID must refuse a compile request
even if the client specifies the same socket.

## Build and runtime settings

[Build the toolchain](../../README.md#build-the-toolchain) lists the supported host
configurations. For a manual CMake configuration, pass cache entries as `-DNAME=value`.
Use absolute paths to the matching LLVM installation. See `CMakeLists.txt` for definitions
and `scripts/ci-linux.sh` for the Linux CI configuration.

| CMake cache entries | Purpose |
|---|---|
| `CMAKE_CXX_COMPILER`, `AGNI_CLANG`, `AGNI_LLVM_VERSION` | C++ compiler for the build, Clang driver for target work and exact LLVM release |
| `AGNI_LLVM_LIBRARY`, `AGNI_LIBCLANG_LIBRARY` | LLVM code generation library and libclang for C bindings |
| `AGNI_LLD`, `AGNI_LLVM_AR`, `AGNI_LLVM_NM` | Linux linker, archiver and symbol inspection tools |
| `AGNI_LLVM_SYMBOLIZER`, `AGNI_LLDB`, `AGNI_PWSH` | Symbolizer, LLDB for debugger tests and PowerShell for gate tests |
| `AGNI_HOST_INCLUDE`, `AGNI_HOST_LIB` | Windows SDK search paths captured from the build environment |
| `AGNI_VENDOR_STAGE` | Staged native libraries, normally `<build>/vendor-stage` |
| `AGNI_SANITIZE`, `AGNI_SANITIZE_THREAD`, `AGNI_FUZZ` | Linux Clang instrumentation. Fuzzing enables ASan and UBSan. TSan requires a separate build. |

A development build uses its configured paths. A relocated installation resolves the
standard library under `share/agni/stdlib` beside the installation's `bin` directory
and looks for native dependencies on the host. Keep the installation tree together.
At runtime, `AGNI_CLANG`, `AGNI_LLD`, `AGNI_LLVM_SYMBOLIZER` and, on Linux,
`AGNI_LLVM_AR` select drivers. `AGNI_LLVM_LIBRARY` and `AGNI_LIBCLANG` select
shared libraries. Set each override to an absolute file path. In particular,
`AGNI_LIBCLANG_LIBRARY` is the CMake entry, while `AGNI_LIBCLANG` is the runtime
environment variable. See `src/native_tools.hpp` for the host search order.

## Evidence and regression test

The Windows x64 Release build at L0.4 had 151 entries in `generated/identity-inputs.txt`.
The nonrecursive globs and manual list in `CMakeLists.txt` missed these inputs.

| Independent observation | Missing from the list |
|---|---|
| 264 distinct repository source paths from the Ninja graph | 116. These include 36 doc, LSP and bind-c sources, three runtime files, the Windows manifest, the hash script and 75 vendored files. |
| Dependency records for all 198 reachable objects | 262 additional paths. These include 224 `.h`, 23 `.hpp`, five `.def` and ten `.inc` files. |
| Union | 378 distinct omissions, including `src/diagnostic_index.inc`, `src/codegen/arch_intrinsics.inc` and `src/bind_c/libclang.def`. |

The Ninja CTest `build-id-inputs` runs `tests/test_build_identity.py` after the `agni` build.
It uses the configured Ninja executable and the following queries. Counts above describe one build and must never become
expected constants.

```sh
ninja -C <build> -t inputs agni
ninja -C <build> -t deps
```

1. Resolve relative paths against the binary directory. Strip enclosing quotes, normalize separators
   and compare by host path rules. Collect the graph inputs and the `.obj` and `.o` outputs among them,
   including custom runtime objects. Read only dependency records for those objects. Require a valid
   record for every reachable compile with a depfile. Reject missing or stale records and empty scans.
2. Take the union. Classify generated paths under the binary directory **before** testing whether a
   path is inside the source tree. Compare all remaining repository files against the identity list.
   Report every uncovered path and its origin. Ignore external SDK paths in this source comparison.
   Audit generated inputs against the producer rules below. Fail on an unclassified generated header.
3. Ninja also reports dependencies introduced by the identity rule itself. The comparison is one-way.
   Check a target source, a formatter source and an included fragment against a shortened list,
   then check the reported paths. Check forbidden inputs separately, including std sources, test
   programs, build outputs and the identity header itself. Run on Windows and Linux.

## Construct the identity

1. `CMakeLists.txt` includes `scripts/compiler_identity.cmake` after the platform link options
   and before the tests. It attaches the generated header to `agni_compiler` and `agni`.
   Start at `agni_bootstrap` and `agni`, walk local linked targets once and collect `SOURCES`
   relative to each target's source directory. Today this includes `crux_frontend`, `crux_codegen`,
   `crux_tool`, `crux_noop`, `crux_runtime` and `crux_blake3`. Include the formatter’s `.agni`
   sources and file-valued `LINK_DEPENDS`
   such as `src/cruxc.manifest`. Resolve conditional entries for the active configuration or fail
   configuration on unsupported expressions. Never silently discard one.
2. Cover includes on the first build using recursive `CONFIGURE_DEPENDS` globs for headers, templates,
   `.inc` and `.def` under `src`, `runtime` and the compiler's vendor roots. Match `*.h`, `*.hpp`, `*.in`,
   `*.inc` and `*.def`. Use the `third_party/` subdirectories `blake3`, `compiler-rt`, `core-math`, `llvm`,
   `llvm-libc` and `tomlplusplus`.
   Include their source pins where present. Share the runtime command input lists with the identity
   rule, including `panic.c`, the C files it includes, `cpu.c`, `os_random.c`, `math.cpp`, compiler-rt
   builtins, forced math headers, CORE-MATH C sources and `runtime/debug/crux.natvis`. This bounded
   overestimate can invalidate an unused header. It works before Ninja has observed the first include.
3. Include `CMakeLists.txt`, `scripts/compiler_identity.cmake`, `scripts/build_id.cmake`,
   `scripts/find_libclang.cmake`,
   `scripts/link_command.cmake`, `scripts/embed_runtime.cmake` and `scripts/embed_text.cmake`.
   Represent generated `config.hpp` and the ASan options header by their configured text. Represent
   `runtime_objects.inc`, `natvis.inc` and intermediate objects and archives by their sources, generators,
   tool identities and flags. Exclude `build_id.hpp`, the two identity control files and the linked
   binaries from the source hash. The control files are dependencies of the hash command. Never add a
   dependency from the hash command to either consuming target.
4. Version the context as `crux-build-id-2`. Record platform, architecture, runtime triple and variants,
   active configuration, C and C++ compiler paths, IDs and versions, pinned clang version, linker and
   archiver selection, configured include and link search paths, sanitizer and fuzz settings. Include
   global and per-configuration C, C++ and link flags, target options and definitions, and per-source
   overrides such as BLAKE3 ISA flags. Preserve the order of options and include paths. Frame variable
   fields by length. Keep the configured paths already embedded in the tools. Moving the configured
   std root can change the ID even though editing files under it cannot.
5. Deduplicate and sort normalized source-relative paths. Feed the same paths to the input manifest
   and custom command dependencies. Keep the build-time hashing and write-if-changed behavior of
   `scripts/build_id.cmake`. Hash each path and file digest with the versioned context. Reject missing
   files or unrepresentable paths. Changes of list membership must regenerate the list and rerun the
   hash. Never rely on a previous Ninja dependency log to compute the ID.

Leave std source bytes to unit digests and snapshot freshness checks. The formatter consumes std
separately. User packages, staged vendor libraries and project link inputs retain their own keys.
Preserve runtime checks for dynamically selected LLVM and linker inputs. L1.4 depfile support for
user builds is independent.

## Enforce the boundary

The project planner in `src/cli/project_plan.cc` resolves the running `agni` path.
`src/cli/project_build.cc` and `src/cli/compiler_transport.cc` check its marker
against the running build ID before a no-op hit or direct daemon call. A missing or
different marker disables those shortcuts.
A compile fallback invokes the same executable path with `--no-daemon` and drops the
`AGNI_INTERNAL_NOOP_CHECKED` hint so the child checks its inputs. Management commands
also use the executable's own command line when the identity cannot be verified.
The no-op context records the build ID, resolved executable path, size and modification time.

`src/driver/identity_record.cc` emits a retained, read-only `.cruxid` section. Its 73 bytes contain `CRUXID01`,
64 lowercase hexadecimal bytes and a terminating zero. `src/compiler_identity.cpp` reads the
PE32+ or ELF64 section table without loading the binary. Unsupported hosts use the child path.

### Security review

The marker detects incompatible builds. Anyone able to replace a compiler can also copy its
marker. Executable trust and local RPC peer checks remain separate requirements.

* Each read checks the offset and remaining file length before allocating up to 256 KiB.
  The reader caps PE sections at 96 and ELF sections at 4,096. It requires exactly one
  well-formed, read-only marker and rejects ambiguous or truncated inputs. Windows holds
  a read handle denying writes and deletion and compares the volume and file index again.
  Linux uses a nonblocking open, checks the opened regular file and compares its device,
  inode, size, modification time and change time with the selected path after reading.
  Verification does not lock the installation between commands.
* The default endpoint includes the build ID and the selected LLVM and libclang identities.
  Each library contributes its path, size and modification timestamp, or a missing-file marker.
  An explicit `AGNI_DAEMON_SOCKET` can point
  clients from different builds at the same worker. Protocol v2 prefixes every compile
  payload with a fixed-width build ID. The decoder checks all 64 bytes before copying the
  field. Both listeners require equality with the local build before queueing, applying
  client settings or accessing caches. A mismatch closes the RPC, allowing local fallback.
  Peer checks, the 4 MiB frame bound and argument and environment limits still apply.
  If the native library selection changes under a running worker, restart the worker
  or use `AGNI_DAEMON=off`. The endpoint key and the wire protocol have separate versions.
* `tests/hash.cpp` covers malformed and old wire messages, truncated section tables, duplicate
  markers, invalid sizes, offsets and flags, and equal-metadata replacements.

## Delivery and acceptance

1. Build `agni` from a clean Ninja directory. Check that the formatter archive is generated
   before the final link. Repeat the build and verify that Ninja has no work. The `build-id`
   test checks hashing, input membership and content-preserving rewrites.
2. In a disposable checkout change an LSP source, a nested include, a formatter source,
   a vendor header, a runtime input and a C flag separately. Each must change the ID.
   Restoring the input must recover the original ID. Changing a standard library comment
   leaves the ID alone. A used standard library function must still refresh its program result.
3. Exercise the marker reader, worker protocol and package driver. In `tests/test_project.py`,
   check `test_symlinked_agni_resolves_its_own_identity`, `test_noop_build_runs_in_driver`,
   `test_noop_miss_hint_skips_duplicate_check` and `test_daemon_direct_ipc_and_fallback`.
   Use an isolated endpoint to check reuse, mismatched IDs and fallback behavior.
4. Warm caches with build A, repeat with changed build B in the same cache root and compare against
   a clean B build. Check diagnostics, executable behavior, summary and object misses on the change,
   then hits on an unchanged repeat. Run `--verify-incremental` and the existing no-op and daemon
   tests. Record clean, one-source edit and unchanged build times on a quiet host. Document any
   conservative invalidation and measured cost with the implementation.

## Implementation notes for the input collector

`scripts/compiler_identity.cmake` walks the linked targets before attaching the generated header
to `agni_compiler` and `agni`. Runtime commands share their inputs with the collector. The generator rejects
unsupported expressions in source and link dependencies. It records ordered settings, then passes
the two configured headers to the hash script as direct dependencies. Multi-configuration builds
use separate context files and headers. The tidy and quality targets prepare headers for every
configuration in the compilation database. Running `scripts/check_cpp.py` directly generates
any missing headers. A new or removed header under one of the listed roots
reconfigures the build. Editing an unused header, a vendor pin or a build rule can invalidate
the build ID. The configured include paths also distinguish build directories.

Run `ctest --test-dir <build> -R '^build-id' --output-on-failure` after building `agni` with
Ninja. On CMake before 3.29 the audit also reads Clang's original runtime depfiles because the
Ninja dependency log omits those custom commands. The audit checks configure-time producers
separately because Ninja can omit their paths from the input query.

## Original implementation results

The original two-executable checks included a compiler swap at a fixed path.
Windows Release and Linux Debug passed these checks and the compiler and project cases for default and
forced endpoints. Tests replace the ID in a disposable compiler copy and preserve its
metadata. A matched pair reuses the resident worker and can complete a warm no-op without
spawning the compiler. After a swap, the old worker executes zero extra requests. The
changed build misses the old summary and object cache entries, matches a clean build
and then hits its own cache. Incremental verification also passes.

On Windows x64 Release, the new manifest covered the observed inputs for 198 reachable objects
and included 543 files. Clean builds of each tool alone and the pair succeeded. Repeating each
build did no work. Both executables contained the same ID. The hash and graph tests also passed
on Linux x64 Debug with CMake 3.28.3. Independent edits to an LSP source, a nested include,
a BLAKE3 header, a runtime source and the C flags each changed the ID. Restoring each input
recovered the original ID. Adding and removing a previously unseen header had the same effect.
Changing the C++ visibility preset from default to hidden on Linux also changed the ID, and
restoring the preset recovered the original ID.
Editing a std comment left the ID unchanged. With the same compiler and cache, changing the
body of `i32.max` changed a probe's exit code from 17 to 13 and restoring it returned 17.
One Windows run with concurrent work took 116 seconds for a clean pair at five jobs, 7.9 seconds
for the LSP edit at four jobs and 0.12 seconds unchanged.

## Windows timing follow-up

On 2026-12-12 we measured a Release build of `90106e600` on Windows x64 with Clang 23.1.1.
Each trial used a fresh Ninja build directory. We timed `ninja -C <build> -j4 cruxc crux`
after configuration. A comment in `src/lsp/diagnostics.cpp` changed the shared ID and caused
both tools to relink. The next build reported no work and preserved the header timestamp.
Restoring the source restored the original ID. Both binaries contained the expected ID at
each step.

The first edited build took 7.020 seconds and the unchanged build took 0.055 seconds.
The load samples before and after these two builds showed 4% and 6% CPU use respectively,
with no competing build tools. The second edit and unchanged samples showed interference.

We excluded four clean builds at 70.47, 80.43, 76.60 and 79.11 seconds. Each started
below 12% CPU use with no other build tool detected. Each post-build check detected
another compiler process. The fourth run ended at 79% CPU use.

The fifth clean build took **73.448 seconds**. The two tools contained the same ID.
CPU use was 8% before and 4% after the build. A process watcher took 89 samples
during the build. It observed Ninja and short CMake invocations consistent with
the runtime and header generation steps in the Ninja log. It observed no competing
build. The sampling interval of about 800 ms can miss brief jobs. This single
clean measurement and the earlier quiet edit and no-op timings give a baseline
for this host. They came from separate trials.
