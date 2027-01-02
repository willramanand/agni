#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "cli/TargetDoctor.hpp"
#include "driver/DaemonRequest.hpp"
#include "driver/link/AndroidNdkResolver.hpp"
#include "Noop.hpp"
#include "Target.hpp"
#include "target/AndroidTarget.hpp"
#include "target/TargetPlan.hpp"
#include "target/TargetSdkManifest.hpp"

namespace
{
namespace Fs = std::filesystem;

void Check(int& failures, bool condition, std::string_view message)
{
    if (!condition)
    {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void WriteFile(const Fs::path& path, std::string_view content)
{
    Fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

auto MakeFakeNdk(const Fs::path& root, std::string_view revision = "30.0.16248370", int minApi = 21, int maxApi = 37,
                 bool includeX64 = true) -> Fs::path
{
    WriteFile(root / "source.properties",
              "Pkg.Desc = Android NDK\nPkg.Revision = " + std::string(revision) + "\nPkg.ReleaseName = r30\n");
    std::string abis = R"({
  "arm64-v8a": {
    "bitness": 64,
    "default": true,
    "deprecated": false,
    "proc": "aarch64",
    "arch": "arm64",
    "triple": "aarch64-linux-android",
    "llvm_triple": "aarch64-none-linux-android"
  })";
    if (includeX64)
    {
        abis += R"(,
  "x86_64": {
    "bitness": 64,
    "default": true,
    "deprecated": false,
    "proc": "x86_64",
    "arch": "x86_64",
    "triple": "x86_64-linux-android",
    "llvm_triple": "x86_64-none-linux-android"
  })";
    }
    abis += "\n}\n";
    WriteFile(root / "meta" / "abis.json", abis);
    WriteFile(root / "meta" / "platforms.json",
              "{\"min\": " + std::to_string(minApi) + ", \"max\": " + std::to_string(maxApi) + "}\n");
#ifdef _WIN32
    constexpr std::string_view k_HostTag = "windows-x86_64";
    constexpr std::string_view k_Ext = ".exe";
#elif defined(__APPLE__)
    constexpr std::string_view k_HostTag = "darwin-x86_64";
    constexpr std::string_view k_Ext = "";
#else
    constexpr std::string_view k_HostTag = "linux-x86_64";
    constexpr std::string_view k_Ext = "";
#endif
    const Fs::path k_Tc = root / "toolchains" / "llvm" / "prebuilt" / std::string(k_HostTag);
    for (const std::string_view k_Tool : {"clang", "ld.lld", "llvm-ar", "llvm-readelf"})
    {
        WriteFile(k_Tc / "bin" / (std::string(k_Tool) + std::string(k_Ext)), "stub");
    }
    Fs::create_directories(k_Tc / "lib" / "clang" / "21" / "include");
    Fs::create_directories(k_Tc / "sysroot" / "usr" / "include" / "aarch64-linux-android");
    Fs::create_directories(k_Tc / "sysroot" / "usr" / "include" / "x86_64-linux-android");
    Fs::create_directories(k_Tc / "sysroot" / "usr" / "lib" / "aarch64-linux-android" / "28");
    Fs::create_directories(k_Tc / "sysroot" / "usr" / "lib" / "aarch64-linux-android" / "30");
    Fs::create_directories(k_Tc / "sysroot" / "usr" / "lib" / "x86_64-linux-android" / "28");
    return root;
}

void TestTargetMatrixAndPredicates(int& failures)
{
    const auto k_All = Agni::TargetDescriptions();
    Check(failures, k_All.size() == 8, "expected 8 target profiles (6 desktop + 2 android)");

    const auto* arm = Agni::FindTarget("android-arm64");
    const auto* x64 = Agni::FindTarget("android-x64");
    const auto* linuxArm = Agni::FindTarget("linux-arm64");
    const auto* winX64 = Agni::FindTarget("windows-x64");
    Check(failures, arm != nullptr && x64 != nullptr && linuxArm != nullptr && winX64 != nullptr, "core targets found");
    if (!arm || !x64 || !linuxArm || !winX64)
    {
        return;
    }

    Check(failures, Agni::IsAndroidTarget(*arm) && Agni::IsAndroidTarget(*x64), "IsAndroidTarget true for Android");
    Check(failures, !Agni::IsAndroidTarget(*linuxArm) && !Agni::IsAndroidTarget(*winX64),
          "IsAndroidTarget false for desktop");
    Check(failures, std::string_view(arm->m_Os) == "android" && std::string_view(arm->m_Environment) == "bionic",
          "android-arm64 os/env");
    Check(failures, std::string_view(arm->m_Abi) == "aapcs64" && Agni::AndroidAbiName(*arm) == "arm64-v8a",
          "android-arm64 abi");
    Check(failures, std::string_view(arm->m_LlvmTriple) == "aarch64-linux-android", "android-arm64 triple");
    Check(failures, std::string_view(x64->m_Os) == "android" && std::string_view(x64->m_Environment) == "bionic",
          "android-x64 os/env");
    Check(failures, std::string_view(x64->m_Abi) == "sysv" && Agni::AndroidAbiName(*x64) == "x86_64",
          "android-x64 abi");
    Check(failures, std::string_view(x64->m_LlvmTriple) == "x86_64-linux-android", "android-x64 triple");

    Check(failures, arm->Family("posix") && x64->Family("posix"), "Android in posix family");
    Check(failures, !arm->Family("windows") && !x64->Family("windows"), "Android not in windows family");
    Check(failures, Agni::TargetPredicateValue("os", "android"), "predicate os(android) allowed");
    Check(failures, Agni::TargetPredicateValue("os", "linux"), "predicate os(linux) allowed");
    Check(failures, Agni::TargetPredicateValue("os", "uefi"), "predicate os(uefi) still allowed (capacity >= 6)");
    Check(failures, Agni::TargetPredicateValue("env", "bionic"), "predicate env(bionic) allowed");
    Check(failures, Agni::TargetPredicateValue("env", "gnu") && Agni::TargetPredicateValue("env", "none"),
          "existing env predicates preserved");
    Check(failures, !Agni::TargetPredicateValue("os", "bogus"), "unknown os rejected");

    // ABI scalars and calling convention
    Check(failures, std::string_view(Agni::CScalarType(*arm, "c_char")) == "u8", "android-arm64 plain char unsigned");
    Check(failures, std::string_view(Agni::CScalarType(*x64, "c_char")) == "i8", "android-x64 plain char signed");
    Check(failures, std::string_view(Agni::CScalarType(*arm, "c_long")) == "i64", "android-arm64 LP64 long");
    Check(failures, std::string_view(Agni::CScalarType(*x64, "c_long")) == "i64", "android-x64 LP64 long");
    Check(failures, !Agni::CExtendsSmallIntegers(*arm), "android-arm64 AAPCS64 does not extend small ints");
    Check(failures, Agni::CExtendsSmallIntegers(*x64), "android-x64 SysV extends small ints");
    Check(failures, !Agni::CBoolZeroext(*arm), "android-arm64 bool not zeroext");
    Check(failures, Agni::CBoolZeroext(*x64), "android-x64 bool zeroext");
    Check(failures, Agni::ResolveCAggregateRule(*arm) == Agni::CAggregateRule::Aapcs64,
          "android-arm64 aggregate Aapcs64");
    Check(failures, Agni::ResolveCAggregateRule(*x64) == Agni::CAggregateRule::SysV, "android-x64 aggregate SysV");

    // Host/CPU/Fast-x64
    Check(failures, !Agni::IsHostTarget(*arm) && !Agni::IsHostTarget(*x64), "Android never host target");
    Check(failures, !Agni::AllowsHostCpu(*arm) && !Agni::AllowsHostCpu(*x64), "Android never allows host cpu");
    Check(failures, Agni::ResolveBackendKey("auto", "-O0", "none", false, "", *x64, false) == "llvm",
          "fast x64 disabled on android-x64");
    Check(failures, Agni::ResolveBackendKey("auto", "-O0", "none", false, "", *arm, false) == "llvm",
          "fast x64 disabled on android-arm64");

    // +reserve-x18 feature
    const auto k_ArmCfg = Agni::MakeBuildConfig(*arm, "", false, {}, {});
    Check(failures, Agni::LlvmTargetFeatures(k_ArmCfg).find("+reserve-x18") != std::string::npos,
          "android-arm64 default LlvmTargetFeatures includes +reserve-x18");
    const auto k_ArmCfgCustom = Agni::MakeBuildConfig(*arm, "", true, {}, {}, false, "generic", {"+crc"});
    const std::string k_ArmFeat = Agni::LlvmTargetFeatures(k_ArmCfgCustom);
    Check(failures, k_ArmFeat.find("+reserve-x18") != std::string::npos && k_ArmFeat.find("+crc") != std::string::npos,
          "android-arm64 custom features preserve +reserve-x18");
    const auto k_X64Cfg = Agni::MakeBuildConfig(*x64, "", false, {}, {});
    Check(failures, Agni::LlvmTargetFeatures(k_X64Cfg).empty(), "android-x64 default LlvmTargetFeatures empty");

    // Error reason round-trip (all 10 Android families)
    for (const std::string_view k_Code :
         {"android_ndk_missing", "android_ndk_revision", "android_api_conflict", "android_abi_mismatch",
          "android_runtime_missing", "android_runtime_abi", "android_link_input", "android_page_alignment",
          "android_operation_unsupported", "android_runner_required"})
    {
        const auto k_Parsed = Agni::ParseTargetErrorReason(k_Code);
        Check(failures, k_Parsed.has_value() && Agni::TargetErrorReasonCode(*k_Parsed) == k_Code,
              "reason round-trip: " + std::string(k_Code));
    }

    // Clang triple formatting
    const auto k_ArmTriple = Agni::AndroidClangTriple(*arm, 28);
    const auto k_X64Triple = Agni::AndroidClangTriple(*x64, 35);
    Check(failures, k_ArmTriple && *k_ArmTriple == "aarch64-linux-android28", "arm64 clang triple");
    Check(failures, k_X64Triple && *k_X64Triple == "x86_64-linux-android35", "x64 clang triple");
    Check(failures, !Agni::AndroidClangTriple(*linuxArm, 28).has_value(), "non-Android triple rejected");
}

void TestApiConflictAndOperations(int& failures)
{
    const auto* arm = Agni::FindTarget("android-arm64");
    Check(failures, arm != nullptr, "arm target present");
    if (!arm)
    {
        return;
    }

    // Default API 28 for pure check
    const auto k_Default = Agni::ResolveAndroidApiLevel({}, false);
    Check(failures, k_Default && k_Default->m_ApiLevel == 28 && !k_Default->m_IsExplicit,
          "default API 28 on pure check");

    // Explicit required for packaged builds
    const auto k_MissingExplicit = Agni::ResolveAndroidApiLevel({}, true);
    Check(failures, !k_MissingExplicit && k_MissingExplicit.error().ReasonCode() == "android_api_conflict",
          "packaged build requires explicit API");

    // Conflict between CLI and manifest
    const std::vector<Agni::AndroidApiConstraint> k_Conflict = {
        {28, Agni::AndroidApiOrigin::Manifest, "android.toml"},
        {30, Agni::AndroidApiOrigin::Cli, "--android-api"},
    };
    const auto k_ConflictRes = Agni::ResolveAndroidApiLevel(k_Conflict, true);
    Check(failures,
          !k_ConflictRes && k_ConflictRes.error().ReasonCode() == "android_api_conflict" &&
              k_ConflictRes.error().m_Message.find("manifest") != std::string::npos &&
              k_ConflictRes.error().m_Message.find("cli") != std::string::npos,
          "API conflict names both origins");

    // Runtime pack floor newer than app rejected; older accepted
    const std::vector<Agni::AndroidApiConstraint> k_NewerRt = {
        {28, Agni::AndroidApiOrigin::Cli, "--android-api"},
        {30, Agni::AndroidApiOrigin::RuntimePack, "target-sdk.json"},
    };
    Check(failures, !Agni::ResolveAndroidApiLevel(k_NewerRt, true).has_value(), "newer runtime pack API rejected");
    const std::vector<Agni::AndroidApiConstraint> k_OlderRt = {
        {30, Agni::AndroidApiOrigin::Cli, "--android-api"},
        {28, Agni::AndroidApiOrigin::RuntimePack, "target-sdk.json"},
    };
    const auto k_OkRt = Agni::ResolveAndroidApiLevel(k_OlderRt, true);
    Check(failures, k_OkRt && k_OkRt->m_ApiLevel == 30, "older runtime pack API accepted");

    // Operations
    Check(failures,
          Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Check, Agni::ArtifactKind::None, false, false, "",
                                         "", "")
              .has_value(),
          "check allowed");
    Check(failures,
          Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::EmitObj, Agni::ArtifactKind::Object, false, false,
                                         "", "", "")
              .has_value(),
          "emit-obj allowed");
    Check(failures,
          Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Build, Agni::ArtifactKind::SharedLibrary, false,
                                         false, "", "", "")
              .has_value(),
          "shared lib allowed");
    Check(failures,
          Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Build, Agni::ArtifactKind::StaticLibrary, false,
                                         false, "", "", "")
              .has_value(),
          "static lib allowed");
    const auto k_Exe = Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Build, Agni::ArtifactKind::Executable,
                                                      false, false, "", "", "");
    Check(failures, !k_Exe && k_Exe.error().ReasonCode() == "android_operation_unsupported", "exe link rejected");
    const auto k_Run = Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Run, Agni::ArtifactKind::Executable,
                                                      false, false, "", "", "");
    Check(failures, !k_Run && k_Run.error().ReasonCode() == "android_runner_required",
          "run rejected with runner_required");
    const auto k_Qemu = Agni::ValidateAndroidOperation(
        *arm, Agni::BuildOperation::Build, Agni::ArtifactKind::SharedLibrary, false, false, "", "qemu-user", "");
    Check(failures, !k_Qemu && k_Qemu.error().ReasonCode() == "android_operation_unsupported", "qemu-user rejected");
    const auto k_Lto = Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Build,
                                                      Agni::ArtifactKind::SharedLibrary, true, false, "", "", "");
    Check(failures, !k_Lto && k_Lto.error().ReasonCode() == "android_operation_unsupported", "LTO rejected");
    const auto k_Pgo = Agni::ValidateAndroidOperation(*arm, Agni::BuildOperation::Build,
                                                      Agni::ArtifactKind::SharedLibrary, false, true, "", "", "");
    Check(failures, !k_Pgo && k_Pgo.error().ReasonCode() == "android_operation_unsupported", "PGO rejected");
    const auto k_San = Agni::ValidateAndroidOperation(
        *arm, Agni::BuildOperation::Build, Agni::ArtifactKind::SharedLibrary, false, false, "address", "", "");
    Check(failures, !k_San && k_San.error().ReasonCode() == "android_operation_unsupported", "sanitizer rejected");
    const auto k_Cpu = Agni::ValidateAndroidOperation(
        *arm, Agni::BuildOperation::Build, Agni::ArtifactKind::SharedLibrary, false, false, "", "", "native");
    Check(failures, !k_Cpu && k_Cpu.error().ReasonCode() == "cpu_native_cross", "native cpu rejected");
}

void TestMetadataAndRuntimeCompatibility(int& failures)
{
    const auto* arm = Agni::FindTarget("android-arm64");
    Check(failures, arm != nullptr, "arm target present");
    if (!arm)
    {
        return;
    }
    const auto k_Props = Agni::ParseNdkSourceProperties("Pkg.Desc = Android NDK\r\nPkg.Revision = 30.0.16248370\r\n");
    Check(failures, k_Props && k_Props->m_PkgRevision == "30.0.16248370", "source.properties parsed");
    Check(failures, !Agni::ParseNdkSourceProperties("Pkg.Desc = NoRev\n").has_value(), "missing Pkg.Revision rejected");

    const auto k_Abis = Agni::ParseNdkAbisJson(
        R"({"arm64-v8a":{"bitness":64,"triple":"aarch64-linux-android","llvm_triple":"aarch64-none-linux-android"}})");
    Check(failures, k_Abis && k_Abis->size() == 1, "abis.json parsed");
    const auto k_Plat = Agni::ParseNdkPlatformsJson(R"({"min":21,"max":37})");
    Check(failures, k_Plat && k_Plat->m_MinApi == 21 && k_Plat->m_MaxApi == 37, "platforms.json parsed");
    if (k_Props && k_Abis && k_Plat)
    {
        // Note: NDK's actual abis.json uses `aarch64-none-linux-android` — verify our validator accepts it!
        const auto k_Ok = Agni::ValidateAndroidNdkMetadata(*arm, 28, *k_Props, *k_Abis, *k_Plat, "30.0.16248370", true);
        if (!k_Ok)
        {
            std::cerr << "INFO: ValidateAndroidNdkMetadata msg: " << k_Ok.error().m_Message << '\n';
        }
        Check(failures, k_Ok.has_value(), "valid NDK metadata accepted");
        const auto k_BadRev =
            Agni::ValidateAndroidNdkMetadata(*arm, 28, *k_Props, *k_Abis, *k_Plat, "27.0.12077973", true);
        Check(failures, !k_BadRev && k_BadRev.error().ReasonCode() == "android_ndk_revision",
              "revision mismatch rejected");
        const auto k_BadApi =
            Agni::ValidateAndroidNdkMetadata(*arm, 99, *k_Props, *k_Abis, *k_Plat, "30.0.16248370", true);
        Check(failures, !k_BadApi && k_BadApi.error().ReasonCode() == "android_api_conflict",
              "out-of-range API rejected");
    }

    Agni::TargetSdkManifest rt;
    rt.m_Profile = "android-arm64";
    rt.m_Triple = "aarch64-linux-android";
    rt.m_Abi = "aapcs64";
    rt.m_Libc = "bionic";
    rt.m_RuntimeAbi = "1";
    rt.m_MinApi = 28;
    rt.m_RuntimeVariants.push_back({Agni::RuntimeVariantKind::O2, "O2", "rt.o", std::string(64, 'a'), true});
    rt.m_Builtins = {"builtins.a", std::string(64, 'b'), true};
    Check(failures, Agni::ValidateAndroidRuntimePackCompatibility(rt, *arm, 28, "1").has_value(),
          "matching runtime ok");
    Check(failures, !Agni::ValidateAndroidRuntimePackCompatibility(rt, *arm, 27, "1").has_value(),
          "newer runtime minApi rejected");
    rt.m_RuntimeAbi = "2";
    const auto k_BadRtAbi = Agni::ValidateAndroidRuntimePackCompatibility(rt, *arm, 28, "1");
    Check(failures, !k_BadRtAbi && k_BadRtAbi.error().ReasonCode() == "android_runtime_abi",
          "runtime ABI mismatch rejected");
    rt.m_RuntimeAbi = "1";
    rt.m_RuntimeVariants[0].m_IsPic = false;
    const auto k_NoPic = Agni::ValidateAndroidRuntimePackCompatibility(rt, *arm, 28, "1");
    Check(failures, !k_NoPic && k_NoPic.error().ReasonCode() == "android_runtime_missing", "non-PIC runtime rejected");
}

void TestNdkResolverSpacesUnicodeAndCacheInvalidation(int& failures, const Fs::path& tempBase, const Fs::path& realNdk)
{
    const auto* arm = Agni::FindTarget("android-arm64");
    const auto* x64 = Agni::FindTarget("android-x64");
    Check(failures, arm != nullptr && x64 != nullptr, "android targets available");
    if (!arm || !x64)
    {
        return;
    }

    // Spaces + Unicode path handling
    const Fs::path k_SpaceUnicodeNdk = tempBase / Fs::path(u8"NDK With Spaces 日本語");
    MakeFakeNdk(k_SpaceUnicodeNdk, "30.0.16248370", 21, 37, true);
    Agni::AndroidProviderRequest req;
    req.m_Target = arm;
    req.m_ApiLevel = 28;
    req.m_ApiExplicit = true;
    req.m_ExplicitNdkPath = k_SpaceUnicodeNdk;
    req.m_RequireRuntimePack = false;
    const auto k_ResolvedFake = Agni::ResolveAndroidProvider(req);
    if (!k_ResolvedFake)
    {
        std::cerr << "INFO: fake NDK error: " << k_ResolvedFake.error().m_Message << '\n';
    }
    Check(failures, k_ResolvedFake.has_value(), "NDK with spaces and Unicode resolved");
    if (k_ResolvedFake)
    {
        Check(failures,
              k_ResolvedFake->m_NdkSource == "cli" && k_ResolvedFake->m_ClangTriple == "aarch64-linux-android28",
              "fake NDK fields match");
    }

    // Wrong revision rejected
    const Fs::path k_WrongRev = tempBase / "ndk-wrong-rev";
    MakeFakeNdk(k_WrongRev, "27.0.12077973");
    req.m_ExplicitNdkPath = k_WrongRev;
    const auto k_RevErr = Agni::ResolveAndroidProvider(req);
    Check(failures, !k_RevErr && k_RevErr.error().ReasonCode() == "android_ndk_revision", "wrong NDK rev rejected");

    // Missing runtime pack when required
    req.m_ExplicitNdkPath = k_SpaceUnicodeNdk;
    req.m_RequireRuntimePack = true;
    const auto k_RtMiss = Agni::ResolveAndroidProvider(req);
    Check(failures, !k_RtMiss && k_RtMiss.error().ReasonCode() == "android_runtime_missing",
          "missing runtime pack rejected");

    // Real NDK resolution + TargetDoctor shared-only PIC probe
    if (!realNdk.empty() && Fs::is_directory(realNdk))
    {
        Agni::AndroidProviderRequest realReq;
        realReq.m_Target = arm;
        realReq.m_ApiLevel = 28;
        realReq.m_ApiExplicit = true;
        realReq.m_ExplicitNdkPath = realNdk;
        realReq.m_RequireRuntimePack = false;
        const auto k_RealArm = Agni::ResolveAndroidProvider(realReq);
        if (!k_RealArm)
        {
            std::cerr << "INFO: real NDK arm64 error: " << k_RealArm.error().m_Message << '\n';
        }
        Check(failures, k_RealArm.has_value(), "real NDK r30 resolved for android-arm64");

        realReq.m_Target = x64;
        const auto k_RealX64 = Agni::ResolveAndroidProvider(realReq);
        Check(failures, k_RealX64.has_value(), "real NDK r30 resolved for android-x64");

        const auto k_DocNoVerify = Agni::Cli::InspectTarget(*arm, "", false, false, realNdk.string(), 28);
        Check(failures,
              k_DocNoVerify.m_Schema == 2 && k_DocNoVerify.m_CapabilityStatus == Agni::Cli::CapabilityStatus::Installed,
              "doctor reports schema 2 installed before verify");
        Check(failures,
              !k_DocNoVerify.m_Link.m_Executable && k_DocNoVerify.m_Link.m_Shared && k_DocNoVerify.m_Link.m_Static,
              "doctor reports static+shared only for Android");

        const auto k_DocVerify = Agni::Cli::InspectTarget(*arm, "", true, false, realNdk.string(), 28);
        if (!k_DocVerify.m_Verify.m_Passed)
        {
            std::cerr << "INFO: doctor verify detail: " << k_DocVerify.m_Verify.m_Detail << '\n';
        }
        Check(failures,
              k_DocVerify.m_Verify.m_Passed &&
                  k_DocVerify.m_CapabilityStatus == Agni::Cli::CapabilityStatus::Verified && k_DocVerify.Ok(true),
              "doctor shared-only PIC probe verifies real NDK android-arm64");

        const auto k_DocVerifyX64 = Agni::Cli::InspectTarget(*x64, "", true, false, realNdk.string(), 28);
        Check(failures, k_DocVerifyX64.m_Verify.m_Passed && k_DocVerifyX64.Ok(true),
              "doctor shared-only PIC probe verifies real NDK android-x64");
    }

    // Noop cache invalidation: API, ABI, NDK stamp, runtime stamp all change context
    Agni::NoopRequest baseReq;
    baseReq.m_SourcePath = (tempBase / "main.agni").string();
    baseReq.m_ModuleRoot = tempBase;
    baseReq.m_CacheRoot = tempBase / "cache";
    baseReq.m_Target = arm;
    baseReq.m_AndroidApi = 28;
    baseReq.m_AndroidNdkStamp = "ndk-stamp-1";
    baseReq.m_AndroidRuntimeStamp = "rt-stamp-1";
    const auto k_CtxBase = Agni::NoopContextFields(baseReq);

    auto apiReq = baseReq;
    apiReq.m_AndroidApi = 30;
    Check(failures, Agni::NoopContextFields(apiReq) != k_CtxBase, "cache key changes on android_api");

    auto abiReq = baseReq;
    abiReq.m_Target = x64;
    Check(failures, Agni::NoopContextFields(abiReq) != k_CtxBase, "cache key changes on android ABI/target");

    auto ndkReq = baseReq;
    ndkReq.m_AndroidNdkStamp = "ndk-stamp-2";
    Check(failures, Agni::NoopContextFields(ndkReq) != k_CtxBase, "cache key changes on NDK stamp");

    auto rtReq = baseReq;
    rtReq.m_AndroidRuntimeStamp = "rt-stamp-2";
    Check(failures, Agni::NoopContextFields(rtReq) != k_CtxBase, "cache key changes on runtime stamp");

    // DaemonRequest extraction & conflict detection
    const auto k_Sel = Agni::ExtractDaemonTargetSelection(
        {"agni", "build", "--target", "android-arm64", "--android-api", "29", "--android-ndk=/custom/ndk"},
        {{"AGNI_ANDROID_NDK", "/env/ndk"}});
    Check(failures,
          k_Sel.m_Error.empty() && k_Sel.m_AndroidApi == 29 && k_Sel.m_AndroidNdk == "/custom/ndk" &&
              k_Sel.m_NdkFromCli,
          "DaemonRequest CLI overrides env");
    const auto k_SelConflict =
        Agni::ExtractDaemonTargetSelection({"agni", "build", "--android-api=28", "--android-api=30"}, {});
    Check(failures,
          !k_SelConflict.m_Error.empty() && k_SelConflict.m_Error.find("android_api_conflict") != std::string::npos,
          "DaemonRequest rejects conflicting --android-api");
}

} // namespace

auto main(int argc, const char* const* argv) -> int
{
    int failures = 0;
    const Fs::path k_TempBase = Fs::temp_directory_path() / "agni-a1-target-tests";
    std::error_code ec;
    Fs::remove_all(k_TempBase, ec);
    Fs::create_directories(k_TempBase, ec);
    const Fs::path k_RealNdk = argc > 1 ? Fs::path(argv[1]) : Fs::path();

    TestTargetMatrixAndPredicates(failures);
    TestApiConflictAndOperations(failures);
    TestMetadataAndRuntimeCompatibility(failures);
    TestNdkResolverSpacesUnicodeAndCacheInvalidation(failures, k_TempBase, k_RealNdk);

    Fs::remove_all(k_TempBase, ec);
    if (failures == 0)
    {
        std::cout << "A1_TARGET_TESTS: OK\n";
        return 0;
    }
    std::cerr << "A1_TARGET_TESTS: FAILED (" << failures << ")\n";
    return 1;
}
