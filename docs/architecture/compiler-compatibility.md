# Compiler compatibility register

> Status — implemented. Reviewed at `ae15a1d3a`.

Agni is the installed compiler, formatter, project tool and language server.
The [installation and naming guide](agni-naming-sweep.md) defines user-facing
names. Phase 4 completed the `crux` -> `agni` cutover across CMake targets,
configure macros, generators, binary identity, runtime/lowering/IR/debug ABI,
stored cache/snapshot/daemon formats, and removed legacy Crux migration guards.

## Completed cutover summary

- **Host namespace & private tooling:** All host C++ lives under `Agni::...`
  with Agni C++ Engineering Standard 1.1 promoted to repo root
  ([STYLE_GUIDE.md](../../STYLE_GUIDE.md)). CMake targets (`agni_frontend`,
  `agni_codegen`, `agni_noop`, `agni_tool`, `agni_runtime`, `agni_blake3`,
  `agni-*` tests/fuzzers), configure macros (`AGNI_*`), `src/agni.manifest`,
  `src/Utf8.h` (`AgniUtf8*`, `agni_utf8_*`), `AGNI_ARCH_ROW`/`AGNI_ARCH_IMM_ROW`,
  LSP probes (`__agni_probe*`), doc HTML/JS (`AGNIDOCLINK`, `window.AGNI_SEARCH`,
  `agni-search`, `agni-results`), and developer tool variables (`AGNI_TIDY_JOBS`,
  `AGNI_TEST_SHARD`, `AGNI_TEST_JOBS`, `AGNI_TEST_NO_FAILFAST`) are migrated.
- **Binary identity & debugger assets:** Compiler identity uses section
  `.agniid`, signature `AGNIID01`, retained C symbol `agni_compiler_identity`,
  and context prefix `agni-build-id-1` (see [build identity](build-identity.md)).
  `share/agni/debug/` ships `agni.natvis` (`<!-- agni:enums -->`), `agni_gdb.py`,
  and `agni_lldb.py`.
- **Runtime, lowering, IR & C header ABI:** Runtime hooks (`agni_rt_*`,
  `agni_allocate`, `agni_try_allocate`, `agni_deallocate`, `agni_panic`,
  `agni_math_*`, `agni_cpu_features`), mangling (`agni_fn_*`, `agni_fn_p_*`,
  `agni_vt$`, `agni_user_*`), debug tags (`agni.optional.tag`, `agni.result.tag`),
  generated C headers (`_AGNI_ABI_`, `_agni_abi_ref`, `agni_f32x4`, `AGNI_SIMD_`),
  and runtime reports (`agni-trace`, `agni-frame`, `--agni-test-*`, `--agni-bench-*`,
  `agni.alloc`, `agni.free`, `agni.drop`) all use `agni` contracts.
- **Stored records & protocols:** Daemon frames use `AGND01`, syntax codec uses
  `AGNA01`, standard snapshots use `std.agnimod` / `AGMD01`, package snapshots
  use `.agnipkgmod` / `AGPK01`, and all cache/incremental/object/link/package
  domains use `agni-*` prefixes.
- **Legacy migration guards removed:** `.cx` extension rejection, `crux.toml`/
  `crux.lock`/`.crux` guards, reserved `crux` package root, `crux:allow`
  directive handling, `CRUX_REGISTRY_TOKEN` redaction, and old `crux`/`cruxc`
  upgrade cleanup have been removed.

## Preserved external exceptions

- **Vendored C archives:** Staged third-party C library symbol prefixes
  (`crux_aws_lc_*`, `crux_zstd_*`, `crux_zlib_ng_*`, `crux_nghttp2_*`,
  `crux_argon2_*`) remain intact so existing staged vendor archives keep linking
  via `@link::vendor` (`NormalizeVendorPrefix` in `src/sema/passes/CSymbols.cpp`).
- **Historical & external pins:** Historical repository URLs in the
  [decision ledger](../ledger.md), old benchmark keys read by
  `scripts/benchmark_runtime.py`, and the sibling checkout lookup for
  `clynx-packages` in `tests/package_plan.py` remain pinned. Treat ordinary
  identifiers such as `frame.cx` separately from file extensions. Run
  `doc-rationale` and `doc-links` after documentation edits.
