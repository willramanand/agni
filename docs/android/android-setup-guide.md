# Agni Android Setup & Qualification Guide

- **Status**: Active (`feat-android-platform` worktree)
- **Agni Base SHA**: `c010017ad7a1dd35f4318eb481f5227217f71c46`
- **Agni Packages Base SHA**: `5e70f89d6497426c8a66192a32f06f55aa62533e`
- **Last Verified Against**: `evidence/android/toolchain-lock.json`

## 1. Verified Pinned Toolchain Revisions

All tool versions and SHA-256 digests are locked in `evidence/android/toolchain-lock.json` and installed in isolated roots without modifying user-global SDK or Gradle state (`ISO-02`).

| Component | Verified Version / Revision | Isolated / Verified Path | Notes |
| --- | --- | --- | --- |
| **Android NDK** | **r30** (`30.0.16248370`, Clang 21.0.0) | `C:\repos\android-work\state\sdk\ndk\30.0.16248370` | API 21..37; target floor API 28; ABIs `arm64-v8a`, `x86_64` |
| **Android SDK Platform** | API 35 (rev 1) | `C:\Users\willr\AppData\Local\Android\Sdk\platforms\android-35` | Read-only system SDK |
| **Android Build-Tools** | `35.0.0` | `C:\Users\willr\AppData\Local\Android\Sdk\build-tools\35.0.0` | Provides `zipalign`, `apksigner`, `aapt2` |
| **Android Platform-Tools** | `adb 35.0.1-11580240` | `C:\Users\willr\AppData\Local\Android\Sdk\platform-tools\adb.exe` | Device transport |
| **Android Emulator** | `34.2.16.0` (build `12038310`) | `C:\Users\willr\AppData\Local\Android\Sdk\emulator\emulator.exe` | `android-35/google_apis_playstore/x86_64` image present |
| **Android cmdline-tools** | `24.0` (build `17093898`) | `C:\repos\android-work\state\sdk\cmdline-tools\latest` | `avdmanager`, `sdkmanager` |
| **Gradle** | `8.10.2` | `C:\repos\android-work\state\sdk\gradle-8.10.2\bin\gradle.bat` | SHA-256 `31c55713e40233a8303827ceb42ca48a47267a0ad4bab9177123121e71524c26` |
| **bundletool** | `1.18.3` | `C:\repos\android-work\state\sdk\bundletool\bundletool-all-1.18.3.jar` | AAB validation & device-spec split verification |
| **JDK (Primary)** | GraalVM JDK `21.0.7+8-LTS` | `C:\Program Files\Java\graalvm-jdk21` | Recommended `JAVA_HOME` for Gradle / AGP |
| **Host LLVM (Windows)** | `23.1.1` | `C:\Program Files\LLVM\bin` | Host C++23 compiler (`clang++`); use NDK `llvm-readelf.exe` for ELF audits |
| **Vulkan SDK (Host)** | `1.4.341.1` | `C:\VulkanSDK\1.4.341.1` | Desktop Vulkan validation controls |
| **CMake / Ninja / Python** | `4.2.1` / `1.13.2` / `3.13.14` | Host PATH | Build & verification tooling |

## 2. Isolated Environment Variables

Always isolate Gradle caches, daemon sessions, AVD state, and NDK discovery before running Android commands:

```powershell
$env:GRADLE_USER_HOME = "C:\repos\android-work\state\gradle"
$env:AGNI_DAEMON      = "0"
$env:AGNI_ANDROID_NDK = "C:\repos\android-work\state\sdk\ndk\30.0.16248370"
$env:ANDROID_HOME     = "C:\Users\willr\AppData\Local\Android\Sdk"
$env:ANDROID_AVD_HOME = "C:\repos\android-work\state\emulator"
$env:JAVA_HOME        = "C:\Program Files\Java\graalvm-jdk21"
```

## 3. Building Agni (Windows x64 Host)

Use the VS 18 (`vcvars64.bat`) + Clang 23.1.1 + Ninja baseline build command:

```cmd
cmd /c ""C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake -S C:\repos\android-work\agni -B C:\repos\android-work\state\build-android -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER="C:/Program Files/LLVM/bin/clang++.exe" -DBUILD_TESTING=ON && cmake --build C:\repos\android-work\state\build-android --target agni"
```

## 4. Core Android CLI Workflows

```powershell
# 1. Pure offline source check & object emission (requires NO NDK)
agni check --target android-arm64 --android-api 28 src/lib.agni
agni build --target android-arm64 --android-api 28 --emit-obj -o out/lib.o src/lib.agni

# 2. Verify toolchain & NDK provider readiness (disconnected phone does not fail build verification)
agni android doctor --format json

# 3. Inspect authorized devices / emulators
agni android devices --format json

# 4. Build static archive + C header or shared library (16 KB ELF aligned)
agni build --target android-arm64 --android-api 28 --lib static --emit-header out/agni_core.h -o out/libagni_core.a
agni build --target android-arm64 --android-api 28 --lib shared -o out/libagni_core.so

# 5. Generate typed JNI bindings (Kotlin facade + C adapter + version script + R8 keep rules + manifest)
python tools/android/bindgen/agni_bindgen.py --descriptor bindings.json --header out/agni_core.h --kotlin-out gen/kt --c-out gen/c --version-script-out gen/exports.map --keep-rules-out gen/keep.pro --manifest-out gen/binding-manifest.json

# 6. Audit final ELF shared libraries & static archives
python tools/android/elf-audit/elf_audit.py --readelf "$env:AGNI_ANDROID_NDK\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe" --input out/libagni_core.so

# 7. Build, package, and test Android apps
agni new --template android my-app
agni android build --variant debug --abi arm64-v8a
agni android package --apk --release
agni android package --aab --release
agni android test --device <serial> --format json
agni android logs --device <serial>
```

## 5. Benchmark Comparison & Qualification (B01–B22, QA-05)

```powershell
# Run mandatory comparator self-tests (identical, injected delay, missing baseline, CPU mismatch, non-positive, malformed, noisy inconclusive, all 22 budgets)
python tools/android/bench-comparator/test_comparator.py -v

# Compare baseline vs candidate JSON or CSV records
python tools/android/bench-comparator/run_comparator.py compare --baseline baseline.json --candidate candidate.json --out-dir out/bench-report

# Run paired desktop compiler/no-op/object-gen benchmarks (B01, B02, B03, B04, B05, B07)
python tools/android/bench-comparator/run_comparator.py run-desktop --baseline-bin C:\repos\android-work\state\build-base\agni.exe --candidate-bin C:\repos\android-work\state\build-android\agni.exe --out-dir C:\repos\android-work\state\out\bench-desktop --ndk-path "$env:AGNI_ANDROID_NDK"
```

## 6. Support Matrix & Environment Boundaries

| Lane / Capability | Status on Current Workstation | Notes |
| --- | --- | --- |
| **Windows x64 Producer Host** | Supported & Active | Full C++23 compiler, NDK r30 cross-compile/link, ELF audit, Gradle/APK/AAB packaging |
| **Linux x64 Producer Host** | Blocked (No Linux host in workspace) | CI workflow `.github/workflows/android.yml` authored; physical Linux host runs remain **Blocked** in acceptance ledger |
| **Android x86_64 Emulators (E1/E2/E3)** | Verified Running (`emulator-5556`, `emulator-5558`, `emulator-5560`) | Isolated AVDs under `ANDROID_AVD_HOME=C:\repos\android-work\state\emulator`: E1 `emulator-5558` (API 28 4 KB), E2 `emulator-5556` (API 35 4 KB), E3 `emulator-5560` (API 35 **16 KB** `getconf PAGE_SIZE=16384` via isolated `emulator 37.3.10`) |
| **Physical ARM64 Device (D1)** | Blocked (0 physical ADB devices attached) | Physical ARM64 Vulkan 1.3 GPU, 60/120 Hz pacing, 2h soak, CameraX/Location/Biometric/Play Billing live runs remain honestly **Blocked** |
| **16 KB Page-Size Verification** | Verified Statically & Live (`emulator-5560`) | `-Wl,-z,max-page-size=16384`, `zipalign -P 16`, AND live 16 KB kernel execution (`sysconf(_SC_PAGESIZE)==16384`, `mmap`/`mprotect` PASS) verified on `emulator-5560` |
| **Architecture Decision Records** | Complete (`docs/android/adr/ADR-01`..`ADR-08`) | Target identity, NDK ownership, API floor, packaging, JNI safety, Rhift Vulkan, Veyl SDK split, lifecycle sync |
