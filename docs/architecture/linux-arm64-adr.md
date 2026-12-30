# Linux ARM64 Toolchain and Cross-Compilation Architecture

> Status — accepted. Reviewed at `aca8811dc`.

## Context

At `aca8811dc`, Agni supports checking and `--emit-obj` object emission for six profiles
(`windows-x64`, `windows-arm64`, `linux-x64`, `linux-arm64`, `macos-x64`, `macos-arm64`),
but `NativeTargetAvailable` conflates host execution, object generation, runtime embedding,
and linking into a single boolean. Linked builds for `linux-arm64` fail with `E0901`, and
Linux bootstrap scripts hardcode `x86_64-unknown-linux-gnu`.

This ADR defines the architecture for native Linux ARM64 support and relocatable
cross-compilation from `linux-x64` and `windows-x64` hosts to `linux-arm64`.

## Decisions

1. **Split target capability queries from host identity.**
   Replace single-boolean `NativeTargetAvailable` gating with explicit capability checks:
   host target check, `--cpu=native` permission (rejected on foreign targets with
   `cpu_native_cross`), object emission capability, link provider resolution (embedded host
   runtime vs verified external target SDK), and execution plan (direct vs explicit
   `--runner qemu-user`, never silent fallback).
2. **Enforce strict minimum-requirements boundaries.**
   - `check`: requires no SDK, LLVM target machine, linker, or runner.
   - `build --emit-obj`: requires LLVM object emission only; no runtime, linker, or runner.
   - Static library (`--lib static`): requires target runtime/builtins (PIC) and archiver; no executable CRT.
   - Executable, shared library, and test executable: require verified target SDK (runtime, target libs, CRT, linker).
   - `run` and `test`: require a compatible execution plan; `--runner qemu-user` is explicit and Linux-host only.
3. **Ship relocatable, symlink-free target SDKs (`target-sdk.json` schema v1).**
   SDK archives are built separately from host compiler distributions and carry `schema`, `id`,
   `profile`, `triple`, `abi`, `libc`, `cpu`, `sysroot`, `interpreter` (`/lib/ld-linux-aarch64.so.1`),
   `includeRoots`, `libraryRoots`, `runtimeAbi`, `runtimeVariants`, `builtins`, and `inventory`
   (`files.json` SHA-256 digests). Upstream absolute symlinks inside the sysroot are normalized
   to contained relative copies so SDKs extract cleanly on Windows without Developer Mode or
   symlink privileges, while glibc linker scripts preserve target-relative paths.
4. **Use host Clang + LLD in GNU ELF flavor with sanitized environments.**
   Cross-linking `linux-arm64` on both Linux and Windows hosts invokes host Clang and `ld.lld`
   with `--no-default-config --target=aarch64-unknown-linux-gnu --sysroot=<sdk>` and strips host
   search variables (`CPATH`, `CPLUS_INCLUDE_PATH`, `LIBRARY_PATH`, `INCLUDE`, `LIB`,
   `PKG_CONFIG_*`). Windows hosts never invoke `lld-link` or emit `.exe` suffixes for Linux ELF
   outputs.
5. **Isolate foreign build outputs and cache identities.**
   Native default output paths remain unchanged. Foreign builds default to
   `.agni/build/<target>/<profile>/`; explicit `-o` overrides the default. Cache and no-op
   identities include triple, data layout, effective CPU/features, opt level, backend, reloc/code
   model, runtime ABI/variant fingerprint, and SDK stamp — never runner settings. Verified warm
   no-ops never load LLVM or recursively walk the sysroot.
6. **Keep host/target layer boundaries enforced.**
   Per `scripts/compiler_layers.toml`, `target` depends only on `abi base support protocol`
   (pure data/validation, no filesystem or LLVM). Disk loading and verification live in
   `driver/link`.
7. **Support explicit rollback via generation-pinned SDKs and versioned caches.**
   Operators roll back by selecting a prior known-good target SDK directory paired with the
   matching Agni release archive. Incompatible cache/daemon record schemas miss cleanly without
   cross-target reuse.

## Support Matrix

| Target / Host | Profile / Triple | ABI / Libc / CPU Floor | Status & Mode |
| --- | --- | --- | --- |
| `linux-arm64` (target) | `aarch64-unknown-linux-gnu` | ELF64 LSB, LP64, AAPCS64, glibc (Ubuntu 24.04 ARM64 baseline), CPU `generic` (FP+NEON, no unintended LSE/SVE), kernel/loader `/lib/ld-linux-aarch64.so.1` | Check + `--emit-obj` at baseline `aca8811dc`; native & cross link via target SDK |
| `linux-x64` -> `linux-arm64` | Host x64 GNU -> AArch64 GNU | Same target SDK payload | Cross build (PIE, DSO, staticlib, test exe); execution via explicit `--runner qemu-user` or transferred `--no-run` bundle |
| `windows-x64` -> `linux-arm64` | Host x64 MSVC -> AArch64 GNU | Same target SDK payload (no WSL required to build) | Cross build (PIE, DSO, staticlib, test exe); test execution via transferred `--no-run` bundle on native ARM64 |
| `linux-arm64` (native host) | `aarch64-unknown-linux-gnu` | Embedded native runtime | Native check, build, link, run, test |
| `windows-arm64`, `macos-x64`, `macos-arm64` | Existing profiles | Existing definitions | Unchanged (`check` + `--emit-obj`; linking not enabled by this ADR) |

## CLI & Diagnostic Contract

- SDK selection precedence: `--target-sdk <PATH>` > `AGNI_TARGET_SDK` > `<prefix>/share/agni/targets/<profile>/`.
  Explicit selection never falls back to host native; `AGNI_TARGET_SDK` never implicitly switches the target profile.
- `agni target doctor --target <profile> [--target-sdk PATH] [--verify] [--format json]` emits a single JSON document (schema `1`) on stdout with `host`, `target`, `triple`, `provider`, `check`, `objects`, `link.{executable,static,shared}`, `execution.{direct,runner}`, and `reasons:[{operation,reason}]`.
- `agni test --no-run --target <profile> [--target-sdk PATH] --format json` emits a portable test transport manifest with relative paths, SHA-256 digests, and modes (zero absolute build-host paths).
- `--runner qemu-user` executes fixed structured argv `qemu-aarch64 -L <loader-root> <exe> [args...]` on Linux hosts only (no shell evaluation, no silent fallback).
- Stable reason codes: `target_unknown`, `cpu_native_cross`, `sdk_missing`, `sdk_target_mismatch`, `tool_missing`, `runtime_variant_missing`, `wrong_machine`, `sysroot_incomplete`, `unsupported_mode`, `runner_missing`, `sdk_changed`, `output_conflict`.

## Release Qualification Milestones

1. **Object-only**: verified at baseline (`aca8811dc`).
2. **Native experimental**: native Linux ARM64 compiler bootstrap, runtime, and core suite.
3. **Cross experimental**: Linux x64 and Windows x64 SDK-backed cross builds with transferred execution.
4. **Compiler qualified**: full XC-001..XC-061 and B01..B15 ledger evidence on candidate SHA.
5. **Veyl-qualified**: native ARM64 and split-SDK Veyl lifecycle and budget checks.

## Verification References

- Baseline map (`XC-001`): `evidence/linux-arm64/baseline-map.md`
- CI & tool inventory (`XC-002`): `evidence/linux-arm64/ci-inventory.json`
- P00 ARM64 controls (`XC-003`/`XC-004`): `evidence/linux-arm64/baseline-controls.json`
- Qualification ledger (76 rows): `evidence/linux-arm64/ledger.csv`
- Related docs: [Linux push checks](linux-ci.md), [Targets manual](../manual/12-targets.md), [Toolchain manual](../manual/02-toolchain.md), [C interop manual](../manual/17-c-interop.md)
