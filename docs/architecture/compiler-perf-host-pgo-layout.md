# Phase P01: Compiler Executable (Host PGO + ThinLTO) and Data Layout Report

> Status — implemented. Reviewed at `31fa0c2ab`.

### Phase and decision
- **Phase ID / Change ID:** P01 (`p01-host-pgo-and-allocations`)
- **Tested revision:** `0d7b1a5a1` + P01 changes (`agni_compiler_architecture`)
- **Decision:** `adopt` (hot-path allocation cuts adopted in stock build; reproducible opt-in Host PGO + ThinLTO presets and provenance pipeline adopted; default build remains `AGNI_HOST_PGO_MODE=OFF`, `AGNI_HOST_LTO=OFF`)
- **Primary workload & hypothesis:** (1) Eliminate verified hot-path heap allocations in Lexer, StringInterner, NameLookup, TypeIdentity/TypeEncoding, SurfaceHash, and CguKeys without changing any observable semantics or exact counters. (2) Build a reproducible Clang 23 IR-PGO (`-fprofile-generate` / `-fprofile-use`) + host ThinLTO (`-flto=thin` + `llvm-ar` + `lld`) pipeline trained on a held-out seed (seed 99, 20 weighted invocations: 25/25/20/15/10/5 mix) and evaluate on held-out seed 1 (`perf_gate --timed`, 15 pairs).
- **Source locations changed:** `CMakeLists.txt`, `cmake/Toolchain.cmake`, `scripts/build.ps1`, `scripts/build-linux.sh`, `scripts/train_host_pgo.py`, `scripts/profile_compiler.py`, `tests/test_host_pgo.py`, `src/syntax/Lexer.cpp`, `src/base/Interner.cpp`, `src/sema/NameLookup.cpp`, `src/sema/ImportedSymbols.cpp`, `src/model/Type.cpp`, `src/model/TypeIdentity.cpp`, `src/model/TypeEncoding.cpp`, `src/base/Hash.cpp`, `src/sema/surface/Hash.cpp`, `src/cache/CguKeys.cpp`.
- **Missing cells:** Linux x64 host PGO/ThinLTO execution (script syntax & CMake flags verified statically; live Linux execution deferred to Linux runner).

### Measurements (Windows x64 i9-13900K, 15 paired samples, held-out seed 1)

| Comparison (10k O0 `--debug=none`) | Scenario | Paired CPU ratio | CPU reduction | Wall ratio | Exact gate |
|---|---|---:|---:|---:|---|
| P01 stock alloc cuts vs Frozen P00 | `noop` | 0.9072 | **-9.3%** | 0.8839 | PASS |
| P01 stock alloc cuts vs Frozen P00 | `one-body` | 0.9588 | **-4.1%** | 0.9852 | PASS |
| P01 stock alloc cuts vs Frozen P00 | `cold` | 0.9911 | **-0.9%** | 1.0064 | PASS |
| P01 Host PGO+ThinLTO vs P01 stock (held-out) | `noop` | 0.8952 | **-10.5%** | 0.9037 | PASS |
| P01 Host PGO+ThinLTO vs P01 stock (held-out) | `one-body` | 0.9856 | **-1.4%** | 0.9911 | PASS |
| P01 Host PGO+ThinLTO vs P01 stock (held-out) | `cold` | 0.9066 | **-9.3%** | 0.8964 | PASS |
| **Cumulative P01 (Allocs + PGO + ThinLTO) vs Frozen P00** | `noop` | **0.7825** | **-21.8%** | **0.7874** | PASS |
| **Cumulative P01 (Allocs + PGO + ThinLTO) vs Frozen P00** | `one-body` | **0.9103** | **-9.0%** | **0.9389** | PASS |
| **Cumulative P01 (Allocs + PGO + ThinLTO) vs Frozen P00** | `cold` | **0.8994** | **-10.1%** | **0.9000** | PASS |

### Verification and release
- **Training provenance:** 35 raw `.profraw` files merged via LLVM 23.1.1 `llvm-profdata` covering 6,542 functions; `train_host_pgo.py --validate` returned `valid: true, errors: []`.
- **Exact counter gate & CTest:** `perf_gate.py` counters match `windows-amd64` identically on both stock P01 and PGO+ThinLTO builds; focused CTest (`l4-2-effect-replay`, `l4-4-split-surface`, `perf-gate`, `perf-daemon-warm`) 4/4 PASS; `test_host_pgo.py` 6/6 PASS.
- **Rollback & isolation:** Host PGO and ThinLTO flags apply exclusively inside `agni_host_core()` (runtime C libraries and Agni user codegen untouched) and default to `OFF`. Any preset can be reverted independently via `-PgoMode Off -HostLto Off`.
- **Next dependency ready:** P02 (Incremental check exact manifest fast path) proceeds against the uniform stock build recipe (`build-release/agni.exe`) and frozen P00 baseline.
