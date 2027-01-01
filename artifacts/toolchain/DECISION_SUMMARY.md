# Self-Contained Agni Toolchain — Qualification & Decision Summary (§10)

**Branch:** `feat-self-contained-toolchain`
**Base commit:** `c010017ad7a1dd35f4318eb481f5227217f71c46` (`v0.20.0`)
**Date:** 2027-01-01

## 1. Change Inventory by Phase

- **Phase 01 (Baseline & Policy):** `cmake/PortableToolchains.json`, `scripts/toolchain/{__init__.py,inventory.py,baseline_probe.py}`, `tests/test_toolchain_inventory.py`. Pure-Python PE32+/ELF64 dependency inventory + 18-check baseline probe.
- **Phase 02 (Centralized Resolver & Host Manifests):** `src/toolchain/{HostManifest,HostLayout,EnvironmentFilter,Resolver}.{hpp,cpp}`, `src/NativeTools.hpp`, `src/Noop.cpp`, `src/driver/{BuildIdentity,OutputPlan,FilePlan,DaemonRequest}.cpp`, `tests/ToolchainResolverTests.cpp`, `scripts/check_native_tool_lookups.py`. Unified `toolchain.json` / `host-files.json` validation, lazy operation demands, explicit override refusal, scoped subprocess env filtering, and daemon LLVM-binding compatibility.
- **Phase 03–04 (Private LLVM/libclang & C Interop):** `src/backend/llvm/LlvmApi.{hpp,cpp}`, `src/ffi/bind_c/{Libclang.{hpp,cpp},BindC.cpp}`, `src/CSource.cpp`, `scripts/toolchain/stage_host_llvm.py`, `tests/test_stage_host_llvm.py`. Process-bound LLVM/libclang loader identity, `--no-default-config` + `-resource-dir` + `--sysroot` consistency across libclang/fallback/C-source, host LLVM stager with ELF/PE closure & `llvm_api.inc` export verification.
- **Phase 05–08 (Unified Target Model, Link Flavors, SDKs & Runtime):** `src/Target.{hpp,cpp}`, `src/target/{TargetPlan,TargetSdkManifest}.{hpp,cpp}`, `src/backend/llvm/Targets.cpp`, `src/link/{CrossLinkPlan,LinkPlan}.{hpp,cpp}`, `src/link/{DevDeps,WindowsCtor}.cpp`, `src/driver/{LinkRuntime,NativeCommand}.cpp`, `src/driver/link/ToolchainResolver.cpp`, `src/platform/VendorCatalog.{hpp,cpp}`, `runtime/{panic.c,crash.c,os_random.c}`, `scripts/{build_target_sdk.py,verify_target_sdk.py,stage_vendors.py}`, `scripts/toolchain/windows_ucrt_probe.py`, `tests/{TargetModelTests,TargetPlanTests,VendorLinkTests}.cpp`, `tests/test_target_sdk.py`. Added `windows-x64-gnu` (`x86_64-w64-windows-gnu`, `CanRunOnHost` separate from `IsHostTarget`), SDK schema 1 + schema 2, `ElfGnu`/`CoffGnu`/`CoffMsvc` linkers, authoritative strict SDK vendor ownership (zero host fallback), MSVC `#pragma comment(lib)` guards, and multi-target SDK builder/verifier.
- **Phase 09 (Trust, Bounded Preflight & SBOM):** `src/toolchain/{ArchivePreflight,Trust}.{hpp,cpp}`, `scripts/toolchain/{trust.py,sbom.py}`, `tests/ToolchainTrustTests.cpp`, `tests/test_toolchain_trust.py`. RFC 8032 Ed25519 (rejecting small-order A/R), TUF v1->v2 dual-threshold rotation/expiry/monotonicity/offline durability, streaming ZIP/tar preflight (rejecting symlinks, hardlinks, traversal, collisions, bombs), SPDX 2.3 SBOM + `component-review.csv` + `NOTICE.txt`.
- **Phase 10 (Diagnostics & Target Lifecycle):** `src/cli/{CommandRoute,TargetStore,TargetDoctor}.{hpp,cpp}`, `src/cli/{Main,ProjectCommand,CliHelp,ProjectReport}.cpp`, `src/driver/Information.cpp`, `tests/TargetLifecycleTests.cpp`. Added `agni doctor [--verify]`, `agni target list|add|remove`, real isolated compile+link+machine+exit-42 probe, atomic per-profile `FileLock` + `SdkReaderLease` target store.
- **Phase 11 (Portable Packaging, Upgrade Safety & Docs):** `src/Upgrade.{hpp,cpp}`, `scripts/{release_payload.py,package_release.py,stage_install.py,release_plan.py}`, `.github/workflows/{release.yml,portable-qualification.yml}`, `docs/manual/{02-toolchain.md,12-targets.md}`, `tests/{test_release_payload.py,test_install_payload.py}`. Isolated portable asset namespace (V17), byte-identical deterministic repacking (P11-01), in-place portable upgrade refusal even with `--force`, side-by-side `--stage-dir` staging.
- **Phase 12 (Benchmarks, Negative Suite & Clean Container Qualification):** `scripts/toolchain/{benchmark_suite.py,verify_negative.py,qualify_clean_linux.py}`, `tests/test_portable_toolchain.py`.

## 2. Support Matrix (Verified vs Experimental / Blocked)

| Host / Target | Provider | Check | Obj | Exe | Static | Shared | Run | Test | C Interop | Status |
|---|---|---|---|---|---|---|---|---|---|---|
| `linux-x64` -> `linux-x64` | Bundled portable | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | **Prototype-qualified on clean `ubuntu:24.04`** (`R-LX`, `R-DEPLOY` PASS) |
| `windows-x64` -> `windows-x64` | External MSVC (`system`) | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | **Preserved & verified** (`K-WM` PASS, byte-identical release output) |
| `windows-x64` -> `linux-arm64` | Cross SDK schema 1 | PASS | PASS | PASS | PASS | PASS | QEMU | PASS | N/A | **Preserved** (`K-XA` PASS via WSL2 + QEMU exit 42) |
| `linux-arm64` -> `linux-arm64` | Bundled portable | Code complete | Code complete | Code complete | Code complete | Code complete | BLOCKED | BLOCKED | BLOCKED | **BLOCKED** (no native ARM64 hardware on this host; CI workflow added) |
| `windows-x64` -> `windows-x64-gnu` | Experimental UCRT SDK | PASS (`layout-vs-llvm`) | Code complete | BLOCKED | BLOCKED | BLOCKED | BLOCKED | BLOCKED | BLOCKED | **BLOCKED** (Phase 07 no-promotion: no MinGW-w64 UCRT sysroot or clean Windows VM on this host; MSVC remains default) |

## 3. Verified Artifacts & Evidence

- **Baseline Windows x64 (`c010017ad`):** `1e6402d384ae1911531a1562d67ae77f3476a02409c37d059048ce7551e149d5` — 18/18 baseline probes PASS, 38 PE32+/vendor dependency rows recorded.
- **Candidate Windows x64 (`73a4c2c62`):** `95d1e5f7dac00de63b537388e8b39f4267e753aa7f87d1b6d5787ee25fc76e94`
  - Unit & integration suites: `agni-toolchain-resolver-tests`, `agni-toolchain-trust-tests`, `agni-target-lifecycle-tests`, `agni-target-plan-tests`, `layout-vs-llvm` (7 targets, 297 LLVM types), `compiler-layers` (1481 inputs, 46 owners, 9330 edges), `check_native_tool_lookups.py`, `format-check` (926 sources, 726 headers), plus all Python suites (`test_toolchain_inventory` 16/16, `test_stage_host_llvm` 10/10, `test_target_sdk` 15/15, `test_toolchain_trust` 5/5, `test_release_payload` 10/10, `test_portable_toolchain` 16/16) PASS.
  - Pre-existing baseline failures confirmed unchanged from `c010017ad`: `cache-record-wire`, `link-size`.
  - Quiet 30-pair A/B benchmarks (`360` raw samples, `win-x64-quiet-01`): B01 PASS (`0.9925`), B07 PASS (`0.9882`), B08 PASS (`1.0009` across 120 pairs), B09 PASS (`1.0000`, `115,712 B`), B05 warm project no-op restored from `5.28x` to `37.0ms vs 35.1ms` (`INCONCLUSIVE`), B15 `doctor --verify` `1,651 ms` (<= 15s) / summary p95 `399.4 ms` (FAIL vs 250ms target due to Windows tool version subprocess spawns).
  - Negative verification V01–V20 (`win-x64-neg-02` + `win-x64-v01-solo`): 14/15 executed cases PASS; V03 exposed pre-existing Windows non-ASCII `CreateProcess` launch (`PKG0002`); V05/V07/V15/V16/V19 require portable Windows UCRT bundle/secondary SDK.
- **Candidate Portable Linux x64 Archive (`73a4c2c62`):** `agni-0.20.0-portable-linux-x64-gnu.tar.gz`
  - **SHA-256:** `b0888e538f6c246204fa05163aa280f6b1ad4e0c8031000dc6fb6e8d22b1ed21`
  - **Size:** 198 MiB compressed (<= 200 MiB B13 target), 2,750 files, byte-identical repack PASS (`REPACK_HASH_1 == REPACK_HASH_2`).
  - **Clean `ubuntu:24.04` (`sha256:541f4bc6...`) Docker qualification (`clean-docker-05`):**
    - Control (`--network=none`): `CONTROL_TOOLS_CLEAN=1` (zero gcc/clang/ld/lld/llvm-ar/python3/git/cmake/ninja).
    - Consumer (`--network=none`, `/opt/agni:ro`): `agni --version`, `capabilities`, `doctor --verify` (1,973/1,973 SDK files + compile/link/ELF/exit-42), `new`, `fmt --check`, `check`, `build`/`run` (dev & release), `test` + `test --release` (1/1 passed), `probe42` (dev & release exit 42), `cprobe` (`[c-source]` release exit 42) -> **`CONSUMER_SEQUENCE_OK=1`**.
    - Secondary Deployment (`R-DEPLOY`, clean `ubuntu:24.04`, `--network=none`, zero Agni files): **`DEPLOY_OK=1`** (exit 42).
    - ELF64 inspection (`probe42-rel`): `PT_INTERP=/lib64/ld-linux-x86-64.so.2`, `DT_NEEDED=[libc.so.6]`, `DT_RPATH=[]`, `DT_RUNPATH=[]`, `GLIBC_2.2.5 / GLIBC_2.34`.

## 4. Per-Host Release Decision & Next Corrective Steps

| Host | Stage Reached | May Advertise Self-Contained? | Remaining Gates Before Release Authorization |
|---|---|---|---|
| **Linux x64** | **Prototype-qualified** (`ubuntu:24.04` clean container + `R-DEPLOY` PASS) | **Not yet released** (candidate ready for CI qualification) | Second glibc distro test, oldest declared glibc floor test, dedicated-host paired Linux B01–B20 benchmarks, external consumer repos (`agni-packages`, Alloy, Veyl, Pageweir, Vortex), official Sigstore signing & legal sign-off. |
| **Linux ARM64** | **Code complete** (cross SDK + QEMU verified) | **No (BLOCKED)** | Native `ubuntu-24.04-arm` clean-container qualification and paired native ARM64 benchmarks via `.github/workflows/portable-qualification.yml`. |
| **Windows x64 (`windows-x64-gnu`)** | **Code complete / Phase 07 BLOCKED** | **No (BLOCKED — MSVC remains default)** | Stage pinned MinGW-w64/UCRT sysroot, complete Phase 07 probes + 11-vendor UCRT rebuild on clean Windows 10/11 VM without VC runtime, resolve V03 non-ASCII Windows process launch, optimize `doctor` summary p95 <= 250ms. |
