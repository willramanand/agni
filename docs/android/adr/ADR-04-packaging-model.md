# ADR-04: Android Native Packaging Model (Static Archive, Shared DSO, AAR, APK, AAB)

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A3-01..A3-06`, `A5-02..A5-05`, `A7-02`, `B20`
- **Owners**: `@a3-native-lib`, `@a5-gradle-cli`, `@qa-reviewer`

## Context

Android applications load native code exclusively as shared libraries (`lib*.so`) inside APK/AAB/AAR `jniLibs/<abi>/` directories via `System.loadLibrary`. Meanwhile, Agni libraries may be consumed either by an external C/NDK build (needing a static archive + C header) or directly by a Kotlin/Veyl Android app (needing a stripped shared DSO with unstripped debug symbols kept separately). Duplicating the Agni runtime across multiple `.so` files causes symbol collisions, double initialization, and footprint bloat.

## Decision

1. **Two Explicit Native Product Kinds**:
   - **Static Archive (`--lib static --emit-header <path> -o lib<name>.a`)**: Deterministic indexed archive of PIC objects (flattened, zero nested archives, zero executable CRT or `main`), paired with a generated C header carrying an ABI fingerprint.
   - **Shared Library (`--lib shared -o lib<name>.so`)**: Linked via NDK Clang driver (`-shared`, `-Wl,-soname,lib<name>.so`, `-fvisibility=hidden`, explicit version script, `-Wl,-z,defs`, `-Wl,-z,max-page-size=16384`, `-Wl,--build-id=sha1`).
   - Standalone executables (`PT_INTERP`) are forbidden on Android targets (`android_operation_unsupported`).
2. **Single-Agni-Graph Packaging Rule**:
   - Each Android app or AAR packages **one** consolidated Agni native shared library per ABI owning one Agni runtime instance (no duplicated runtime or split application graph across multiple Agni DSOs).
   - NDK platform stubs (`libandroid.so`, `liblog.so`, `libc.so`, `libm.so`, `libdl.so`, `libvulkan.so`) are declared in `DT_NEEDED` only and NEVER bundled into `jniLibs/`.
3. **Artifact Separation, Staging & Mandatory ELF Audit**:
   - Developer output, packaged stripped `.so` bytes, and unstripped symbol files (`symbols/<abi>/`) are stored in separate roots and published atomically only after `tools/android/elf-audit/` passes: ELF64, machine match, `ET_DYN`, no `PT_INTERP`, no `DT_TEXTREL`, no host `RPATH`/`RUNPATH`, no `GLIBC_*` symbols, matching SONAME & build ID, approved exports, 16 KB `PT_LOAD` alignment, and allowed `DT_NEEDED` closure.
   - Missing deleted sidecars (headers, manifests, symbols) trigger repair rather than false cache hits (`A3-05`).
4. **Gradle / AAR / APK / AAB Packaging Policy**:
   - Single authority in `android.toml` (no local SDK paths or signing secrets).
   - `--aar` is rejected on app-only modules; `--release` always builds all configured ABIs (never inheriting a single debug ABI).
   - Final packages are verified with `zipalign -v -c -P 16 4`, `apksigner verify --verbose`, and `bundletool validate` / `build-apks` device-spec splits (`A5-05`).

## Consequences

- Independent NDK C consumers (`A3-02`) and release-minified AAR consumers with zero Agni installation (`A5-04`) consume standard artifacts cleanly.
- Package footprint (`B20`) excludes debug payloads, duplicate runtimes, and unselected optional services.
