# ADR-07: Veyl Host Tools vs. Target Runtime SDK Split

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A7-01`, `A7-02`, `A7-09`, `B06`
- **Owners**: `@a7-veyl`, `@a5-gradle-cli`, `@qa-reviewer`

## Context

Previously, `src/integrations/veyl/ProjectBuild.cpp` (`SdkFor`) assumed a single monolithic Veyl SDK and rejected any build where `target != host`. Cross-compiling Veyl UI applications for Android (`android-arm64`, `android-x64`) from Windows x64 or Linux x64 hosts requires running the UIX schema compiler and tooling natively on the **host**, while linking the Veyl runtime and Rhift Vulkan backend compiled for the **target** Android ABI and API level.

## Decision

1. **Two Distinct SDK Artifacts with Versioned Index (`A7-01`)**:
   - **`HostVeylTools`**: Host-native (`windows-x64` or `linux-x64`) CLI and UIX schema/bundle compiler executing on the build workstation.
   - **`TargetVeylRuntime`**: Target-specific (`android-arm64` or `android-x64`, API-level-qualified) Veyl runtime + Rhift implementation.
   - A versioned SDK index validates `(host_arch, target_arch, target_api, uix_schema_version)` compatibility **before** compilation or deployment; mismatched architectures or schema revisions fail immediately with typed diagnostics.
2. **Cache Keys & Incremental UIX Tracking (`A7-09`)**:
   - Both `HostVeylTools` identity and `TargetVeylRuntime` identity are included in compiler and Gradle cache keys.
   - UIX dependency tracking records direct `.uix` files, imported components, and theme definitions so edits to any of those regenerate UIX outputs, while unrelated edits skip UIX regeneration completely (`B05`, `B06`).
3. **Single-Agni-Graph Static Packaging (`A7-02`)**:
   - Application logic, Veyl runtime, and Rhift renderer link into a single consolidated native library per ABI with one Agni runtime graph and one owner per resource (no duplicated application graphs or dual runtime initialization).
4. **Desktop Backward Compatibility**:
   - When `target == host`, desktop native workflows continue using the existing local defaults with zero behavioral change.

## Consequences

- Cross-compilation works identically on Windows x64 and Linux x64 hosts without requiring Android-side UIX compilation.
- Gradle's `compileVeylBundle` runs once per UIX schema/bundle independently of ABI fan-out (`buildAgniNative<Variant><Abi>`), preventing redundant work across ABIs (`B06`).
