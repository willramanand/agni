// Phase 02 unit tests covering P02-01..P02-06:
// - HostManifest / HostInventory strict validation & full disk verification
// - HostLayout canonical root, symlinks, Unicode, spaces, read-only, mode & override handling
// - EnvironmentFilter implicit compiler var scrubbing vs OS essentials
// - Resolver precedence, lazy capability checks, link flavors, invalidation layer separation,
//   and daemon worker compatibility.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "platform/Files.hpp"
#include "toolchain/EnvironmentFilter.hpp"
#include "toolchain/HostLayout.hpp"
#include "toolchain/HostManifest.hpp"
#include "toolchain/Resolver.hpp"

namespace Fs = std::filesystem;
using namespace Agni::Toolchain;

namespace
{

auto Failures() -> int&
{
    static int failures = 0;
    return failures;
}

void Check(bool condition, std::string_view message)
{
    if (!condition)
    {
        std::cerr << "FAIL: " << message << "\n";
        ++Failures();
    }
}

struct TempDir
{
    Fs::path m_Path;
    explicit TempDir(std::string_view tag)
    {
        std::error_code ec;
        m_Path = Fs::temp_directory_path(ec) / StringToUtf8Path("agni_p02_test_" + std::string(tag));
        Fs::remove_all(m_Path, ec);
        Fs::create_directories(m_Path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        Fs::remove_all(m_Path, ec);
    }
};

void WriteFile(const Fs::path& path, std::string_view content)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    const auto k_Ok = Agni::TryWriteWholeFile(path, content);
    Check(k_Ok.has_value(), "write fixture file: " + Utf8PathToString(path));
}

auto MakeValidTargetSdkJson(std::string_view profile, std::string_view triple, std::string_view abi,
                            std::string_view libc, std::string_view arch, std::string_view invSha) -> std::string
{
    const std::string k_FakeSha(64, 'a');
    return std::string("{\n") + "  \"schema\": 1,\n" + "  \"id\": \"sdk-" + std::string(profile) + "\",\n" +
           "  \"profile\": \"" + std::string(profile) + "\",\n" + "  \"triple\": \"" + std::string(triple) + "\",\n" +
           "  \"abi\": \"" + std::string(abi) + "\",\n" + "  \"libc\": \"" + std::string(libc) + "\",\n" +
           "  \"cpu\": \"" + std::string(arch == "aarch64" ? "generic" : "x86-64") + "\",\n" +
           "  \"sysroot\": \"sysroot\",\n" + "  \"interpreter\": \"" +
           std::string(libc == "glibc" ? "/lib64/ld-linux-x86-64.so.2" : "") + "\",\n" +
           "  \"includeRoots\": [\"sysroot/include\"],\n" + "  \"libraryRoots\": [\"sysroot/lib\"],\n" +
           "  \"runtimeAbi\": 1,\n" + "  \"runtimeVariants\": {\n" +
           "    \"O0\": {\"path\": \"runtime/o0.o\", \"sha256\": \"" + k_FakeSha + "\", \"pic\": false},\n" +
           "    \"O2\": {\"path\": \"runtime/o2.o\", \"sha256\": \"" + k_FakeSha + "\", \"pic\": false},\n" +
           "    \"O0_TRACE\": {\"path\": \"runtime/o0-trace.o\", \"sha256\": \"" + k_FakeSha + "\", \"pic\": true}\n" +
           "  },\n" + "  \"builtins\": {\"path\": \"runtime/builtins.a\", \"sha256\": \"" + k_FakeSha +
           "\", \"pic\": true},\n" + "  \"inventory\": \"files.json\",\n" + "  \"inventorySha256\": \"" +
           std::string(invSha) + "\",\n" + "  \"sdkVersion\": \"1.0.0\"\n" + "}\n";
}

auto MakeBundleFixture(const Fs::path& root, std::string_view profile = "linux-x64",
                       std::string_view triple = "x86_64-unknown-linux-gnu", std::string_view abi = "sysv",
                       std::string_view libc = "glibc", std::string_view os = "linux", std::string_view arch = "x86_64",
                       std::string_view llvmVer = "23.1.6") -> std::string
{
    const std::string k_ExecContent = "agni-bin";
    const std::string k_LlvmContent = "llvm-lib-v1";
    const std::string k_LibclangContent = "libclang-v1";
    const std::string k_ClangContent = "clang-bin";
    const std::string k_LldElfContent = "lld-elf";
    const std::string k_LldCoffContent = "lld-coff";
    const std::string k_LldMingwContent = "lld-mingw";
    const std::string k_ArContent = "llvm-ar";

    WriteFile(root / "bin" / "agni", k_ExecContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "lib" / "libLLVM-23.so", k_LlvmContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "lib" / "libclang.so", k_LibclangContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "bin" / "clang", k_ClangContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "bin" / "ld.lld", k_LldElfContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "bin" / "lld-link", k_LldCoffContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "bin" / "ld.lld-mingw", k_LldMingwContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "bin" / "llvm-ar", k_ArContent);
    WriteFile(root / "lib" / "agni" / "llvm" / "lib" / "clang" / "23" / "include" / "stddef.h", "// header");

    const std::string k_SdkInv = "{\"schema\": 1, \"entries\": []}\n";
    const std::string k_SdkInvSha = ComputeSha256Hex(k_SdkInv);
    const std::string k_SdkManifest = MakeValidTargetSdkJson(profile, triple, abi, libc, arch, k_SdkInvSha);
    const std::string k_SdkManifestSha = ComputeSha256Hex(k_SdkManifest);
    const Fs::path k_SdkDir = root / "share" / "agni" / "targets" / StringToUtf8Path(profile);
    WriteFile(k_SdkDir / "files.json", k_SdkInv);
    WriteFile(k_SdkDir / "target-sdk.json", k_SdkManifest);

    const auto k_EntryJson = [](std::string_view rel, std::string_view content, std::string_view role, bool exec,
                                std::string_view comp) -> std::string
    {
        return "    {\"path\": \"" + std::string(rel) + "\", \"size\": " + std::to_string(content.size()) +
               ", \"sha256\": \"" + ComputeSha256Hex(content) + "\", \"role\": \"" + std::string(role) +
               "\", \"executable\": " + (exec ? "true" : "false") + ", \"component\": \"" + std::string(comp) + "\"}";
    };

    const std::string k_HostInv =
        std::string("{\n  \"schema\": 1,\n  \"files\": [\n") +
        k_EntryJson("bin/agni", k_ExecContent, "cli", true, "agni") + ",\n" +
        k_EntryJson("lib/agni/llvm/bin/clang", k_ClangContent, "clang", true, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/bin/ld.lld", k_LldElfContent, "lld-elf", true, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/bin/ld.lld-mingw", k_LldMingwContent, "lld-mingw", true, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/bin/lld-link", k_LldCoffContent, "lld-coff", true, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/bin/llvm-ar", k_ArContent, "ar", true, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/lib/clang/23/include/stddef.h", "// header", "resource-header", false, "llvm") +
        ",\n" + k_EntryJson("lib/agni/llvm/lib/libLLVM-23.so", k_LlvmContent, "llvm", false, "llvm") + ",\n" +
        k_EntryJson("lib/agni/llvm/lib/libclang.so", k_LibclangContent, "libclang", false, "llvm") + "\n  ]\n}\n";
    WriteFile(root / "host-files.json", k_HostInv);
    const std::string k_HostInvSha = ComputeSha256Hex(k_HostInv);

    const std::string k_Manifest =
        std::string("{\n") + "  \"schema\": 1,\n" + "  \"id\": \"test-portable-1\",\n" +
        "  \"compilerBuildId\": \"build-001\",\n" + "  \"host\": {\"os\": \"" + std::string(os) + "\", \"arch\": \"" +
        std::string(arch) + "\"},\n" + "  \"mode\": \"bundled\",\n" + "  \"defaultProfile\": \"" +
        std::string(profile) + "\",\n" + "  \"llvm\": {\"version\": \"" + std::string(llvmVer) +
        "\", \"resourceDir\": \"lib/agni/llvm/lib/clang/23\"},\n" + "  \"tools\": {\n" +
        "    \"llvm\": \"lib/agni/llvm/lib/libLLVM-23.so\",\n" + "    \"clang\": \"lib/agni/llvm/bin/clang\",\n" +
        "    \"lldElf\": \"lib/agni/llvm/bin/ld.lld\",\n" + "    \"lldCoff\": \"lib/agni/llvm/bin/lld-link\",\n" +
        "    \"lldMinGW\": \"lib/agni/llvm/bin/ld.lld-mingw\",\n" + "    \"ar\": \"lib/agni/llvm/bin/llvm-ar\",\n" +
        "    \"libclang\": \"lib/agni/llvm/lib/libclang.so\"\n" + "  },\n" +
        "  \"inventory\": {\"path\": \"host-files.json\", \"sha256\": \"" + k_HostInvSha + "\"},\n" +
        "  \"sdkSchemas\": [1, 2],\n" + "  \"runtimeAbis\": [1],\n" +
        "  \"features\": [\"native\", \"c-import\", \"c-source\"],\n" + "  \"mandatoryFeatures\": [\"native\"],\n" +
        "  \"targets\": [\n" + "    {\"profile\": \"" + std::string(profile) +
        "\", \"manifest\": \"share/agni/targets/" + std::string(profile) + "/target-sdk.json\", \"sha256\": \"" +
        k_SdkManifestSha + "\"}\n" + "  ]\n" + "}\n";
    WriteFile(root / "toolchain.json", k_Manifest);
    return k_Manifest;
}

void TestSha256KnownVectors()
{
    Check(ComputeSha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256 empty string");
    Check(ComputeSha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256 'abc'");
}

void TestHostManifestValidation()
{
    const TempDir k_Tmp("manifest");
    const std::string k_Valid = MakeBundleFixture(k_Tmp.m_Path);
    const auto k_Parsed = ParseHostManifest(k_Valid);
    Check(k_Parsed.has_value(), "valid toolchain.json parses");
    if (k_Parsed)
    {
        const auto k_Inv = LoadAndVerifyHostInventory(k_Tmp.m_Path, *k_Parsed);
        Check(k_Inv.has_value(), "valid host inventory verifies on disk");

        // Extra file must fail full inventory verification.
        WriteFile(k_Tmp.m_Path / "stray.txt", "extra");
        const auto k_Extra = LoadAndVerifyHostInventory(k_Tmp.m_Path, *k_Parsed);
        Check(!k_Extra.has_value() && k_Extra.error().m_Reason == ToolchainErrorReason::InventoryMismatch,
              "extra file rejected by VerifyHostInventory");
        std::error_code ec;
        Fs::remove(k_Tmp.m_Path / "stray.txt", ec);

        // Tampered file (same size!) must fail hash verification.
        WriteFile(k_Tmp.m_Path / "bin" / "agni", "agni-XXX");
        const auto k_Tampered = LoadAndVerifyHostInventory(k_Tmp.m_Path, *k_Parsed);
        Check(!k_Tampered.has_value() && k_Tampered.error().m_Reason == ToolchainErrorReason::InventoryMismatch,
              "same-size tampered file rejected by VerifyHostInventory");
        WriteFile(k_Tmp.m_Path / "bin" / "agni", "agni-bin");
    }

    // Reject duplicate keys.
    const std::string k_Dup = "{\"schema\": 1, \"schema\": 1}";
    Check(!ParseHostManifest(k_Dup).has_value(), "duplicate JSON key rejected");

    // Reject unknown schema.
    std::string badSchema = k_Valid;
    badSchema.replace(badSchema.find("\"schema\": 1"), 11, "\"schema\": 99");
    const auto k_BadSchema = ParseHostManifest(badSchema);
    Check(!k_BadSchema.has_value() && k_BadSchema.error().m_Reason == ToolchainErrorReason::UnsupportedSchema,
          "unknown schema rejected");

    // Reject unknown mandatory feature.
    std::string badFeat = k_Valid;
    badFeat.replace(badFeat.find("\"mandatoryFeatures\": [\"native\"]"), 31,
                    "\"mandatoryFeatures\": [\"quantum-link\"]");
    const auto k_BadFeat = ParseHostManifest(badFeat);
    Check(!k_BadFeat.has_value() && k_BadFeat.error().m_Reason == ToolchainErrorReason::UnsupportedFeature,
          "unknown mandatory feature rejected");

    // Reject invalid paths (traversal, backslash, drive letter, Windows reserved name).
    Check(!ValidateHostRelativePath("../etc/passwd").has_value(), "traversal rejected");
    Check(!ValidateHostRelativePath("a\\b").has_value(), "backslash rejected");
    Check(!ValidateHostRelativePath("C:/foo").has_value(), "drive path rejected");
    Check(!ValidateHostRelativePath("bin/CON.exe").has_value(), "Windows reserved name rejected");

    // Reject unsorted / colliding inventory entries.
    const std::string k_Sha(64, 'b');
    const std::string k_Unsorted = "{\"schema\":1,\"files\":["
                                   "{\"path\":\"b\",\"size\":1,\"sha256\":\"" +
                                   k_Sha +
                                   "\",\"role\":\"r\",\"executable\":false,\"component\":\"c\"},"
                                   "{\"path\":\"a\",\"size\":1,\"sha256\":\"" +
                                   k_Sha +
                                   "\",\"role\":\"r\",\"executable\":false,\"component\":\"c\"}"
                                   "]}";
    Check(!ParseHostInventory(k_Unsorted).has_value(), "unsorted inventory rejected");

    const std::string k_CaseCol = "{\"schema\":1,\"files\":["
                                  "{\"path\":\"A/file\",\"size\":1,\"sha256\":\"" +
                                  k_Sha +
                                  "\",\"role\":\"r\",\"executable\":false,\"component\":\"c\"},"
                                  "{\"path\":\"a/file\",\"size\":1,\"sha256\":\"" +
                                  k_Sha +
                                  "\",\"role\":\"r\",\"executable\":false,\"component\":\"c\"}"
                                  "]}";
    Check(!ParseHostInventory(k_CaseCol).has_value(), "case-folding collision rejected");
}

void TestP0202LazyCapabilities()
{
    const TempDir k_Tmp("lazy");
    MakeBundleFixture(k_Tmp.m_Path);
    const EnvMap k_EmptyEnv;
    const auto k_Layout = DetectHostLayout(k_Tmp.m_Path / "bin" / "agni", true, {}, &k_EmptyEnv);
    Check(k_Layout.has_value() && k_Layout->m_Mode == ToolchainMode::Bundled, "bundled layout detected");
    if (!k_Layout)
    {
        return;
    }

    // Pure check/fmt/version require NO LLVM, NO linker, NO SDK scan.
    for (const OperationKind k_Op :
         {OperationKind::Version, OperationKind::Help, OperationKind::Fmt, OperationKind::New, OperationKind::Check})
    {
        ToolchainRequest req;
        req.m_Operation = k_Op;
        ResolutionInputs inputs;
        inputs.m_Env = k_EmptyEnv;
        const auto k_Plan = ResolveToolchainPlan(req, *k_Layout, inputs);
        Check(k_Plan.has_value(), "lazy op resolves");
        if (k_Plan)
        {
            Check(!k_Plan->m_Required.m_NeedsLlvm && !k_Plan->m_Trace.m_CheckedLlvm, "no LLVM for lazy op");
            Check(!k_Plan->m_Required.m_NeedsLinker && !k_Plan->m_Trace.m_CheckedLinker, "no linker for lazy op");
            Check(!k_Plan->m_Required.m_NeedsSdk && !k_Plan->m_Trace.m_PerformedSdkScan, "no SDK scan for lazy op");
        }
    }

    // C import activates libclang + resourceDir + target includes.
    ToolchainRequest cReq;
    cReq.m_Operation = OperationKind::Check;
    cReq.m_HasCImports = true;
    ResolutionInputs cInputs;
    cInputs.m_Env = k_EmptyEnv;
    const auto k_CPlan = ResolveToolchainPlan(cReq, *k_Layout, cInputs);
    Check(k_CPlan.has_value(), "C import check resolves");
    if (k_CPlan)
    {
        Check(k_CPlan->m_Required.m_NeedsLibclang && !k_CPlan->m_Tools.m_Libclang.Empty(), "libclang resolved");
        Check(k_CPlan->m_Required.m_NeedsResourceDir && !k_CPlan->m_Tools.m_ResourceDir.empty(),
              "resourceDir resolved");
        Check(k_CPlan->m_Required.m_NeedsTargetIncludes && k_CPlan->m_Trace.m_PerformedSdkScan,
              "SDK includes resolved");
        Check(!k_CPlan->m_Required.m_NeedsLinker, "C import check does not need linker");
    }

    // MSVC pure Agni build needs lld-link, NOT unconditional clang.exe.
    ToolchainRequest msvcReq;
    msvcReq.m_Operation = OperationKind::Build;
    msvcReq.m_ArtifactKind = Agni::ArtifactKind::Executable;
    msvcReq.m_TargetProfile = "windows-x64";
    const auto k_MsvcReqs = DeriveToolRequirements(msvcReq, LinkFlavor::CoffMsvc);
    Check(k_MsvcReqs.has_value() && k_MsvcReqs->m_NeedsLinker && !k_MsvcReqs->m_NeedsClang,
          "MSVC pure Agni build does not require clang.exe");

    // GNU Linux/Windows requires clang + matching LLD.
    const auto k_ElfReqs = DeriveToolRequirements(msvcReq, LinkFlavor::ElfGnu);
    Check(k_ElfReqs.has_value() && k_ElfReqs->m_NeedsLinker && k_ElfReqs->m_NeedsClang,
          "ElfGnu build requires clang + LLD");
    const auto k_CoffGnuReqs = DeriveToolRequirements(msvcReq, LinkFlavor::CoffGnu);
    Check(k_CoffGnuReqs.has_value() && k_CoffGnuReqs->m_NeedsLinker && k_CoffGnuReqs->m_NeedsClang,
          "CoffGnu build requires clang + LLD");

    // Static archive needs archiver, NOT exe CRT or linker.
    ToolchainRequest libReq;
    libReq.m_Operation = OperationKind::Build;
    libReq.m_ArtifactKind = Agni::ArtifactKind::StaticLibrary;
    const auto k_LibReqs = DeriveToolRequirements(libReq, LinkFlavor::ElfGnu);
    Check(k_LibReqs.has_value() && k_LibReqs->m_NeedsArchiver && !k_LibReqs->m_NeedsLinker &&
              !k_LibReqs->m_NeedsExecutableCrt && k_LibReqs->m_NeedsPicRuntime,
          "static library needs archiver and PIC runtime without exe CRT");
}

void TestP0201SdkPrecedenceAndRelocation()
{
    // P02-03: Spaces and Unicode in relocated root.
    const TempDir k_Tmp("reloc space üñî");
    MakeBundleFixture(k_Tmp.m_Path);
    const Fs::path k_CliSdk = k_Tmp.m_Path / "cli-sdk";
    const Fs::path k_EnvSdk = k_Tmp.m_Path / "env-sdk";
    const Fs::path k_UserSdk = k_Tmp.m_Path / "user-sdk";

    const std::string k_EmptyInv = "{\"schema\": 1, \"entries\": []}\n";
    const std::string k_EmptySha = ComputeSha256Hex(k_EmptyInv);
    const std::string k_SdkJson =
        MakeValidTargetSdkJson("linux-x64", "x86_64-unknown-linux-gnu", "sysv", "glibc", "x86_64", k_EmptySha);
    for (const auto& dir : {k_CliSdk, k_EnvSdk, k_UserSdk})
    {
        WriteFile(dir / "files.json", k_EmptyInv);
        WriteFile(dir / "target-sdk.json", k_SdkJson);
    }

    const EnvMap k_EmptyEnv;
    const auto k_Layout = DetectHostLayout(k_Tmp.m_Path / "bin" / "agni", true, {}, &k_EmptyEnv);
    Check(k_Layout.has_value(), "relocated Unicode+space root detected");
    if (!k_Layout)
    {
        return;
    }

    const auto* target = LookupTargetProfile("linux-x64");
    Check(target != nullptr, "linux-x64 profile found");

    // 1. CLI wins over env, user, bundled.
    ResolutionInputs in1;
    in1.m_Env["AGNI_TARGET_SDK"] = Utf8PathToString(k_EnvSdk);
    in1.m_ActivatedUserSdkPath = k_UserSdk;
    const auto k_S1 = SelectTargetSdk(*target, *k_Layout, in1, Utf8PathToString(k_CliSdk), std::nullopt);
    Check(k_S1.has_value() && k_S1->m_Origin == SdkOrigin::CliFlag, "CLI SDK beats env/user/bundled");

    // 2. Env wins over user, bundled.
    const auto k_S2 = SelectTargetSdk(*target, *k_Layout, in1, {}, std::nullopt);
    Check(k_S2.has_value() && k_S2->m_Origin == SdkOrigin::EnvVar, "env SDK beats user/bundled");

    // 3. Activated user store wins over bundled.
    ResolutionInputs in3;
    in3.m_ActivatedUserSdkPath = k_UserSdk;
    const auto k_S3 = SelectTargetSdk(*target, *k_Layout, in3, {}, std::nullopt);
    Check(k_S3.has_value() && k_S3->m_Origin == SdkOrigin::ActivatedUserStore, "user SDK beats bundled");

    // 4. Bundled default.
    const ResolutionInputs k_In4;
    const auto k_S4 = SelectTargetSdk(*target, *k_Layout, k_In4, {}, std::nullopt);
    Check(k_S4.has_value() && k_S4->m_Origin == SdkOrigin::Bundled, "bundled SDK selected by default");

    // 5. Missing explicit CLI SDK does NOT fall through to bundled.
    const auto k_BadCli =
        SelectTargetSdk(*target, *k_Layout, k_In4, Utf8PathToString(k_Tmp.m_Path / "nope"), std::nullopt);
    Check(!k_BadCli.has_value() && k_BadCli.error().m_Source == "--target-sdk",
          "missing CLI SDK fails without falling back");

    // 6. Portable flavor with missing toolchain.json returns BrokenInstallation (never System).
    const TempDir k_Broken("broken_portable");
    WriteFile(k_Broken.m_Path / "bin" / "agni", "bin");
    const auto k_BrokenLayout = DetectHostLayout(k_Broken.m_Path / "bin" / "agni", true, {}, &k_EmptyEnv);
    Check(!k_BrokenLayout.has_value() && k_BrokenLayout.error().m_Reason == ToolchainErrorReason::BrokenInstallation,
          "portable flavor missing toolchain.json fails closed");
}

void TestP02040506IdentityWorkerOverridesAndEnv()
{
    const TempDir k_Tmp("id_worker");
    MakeBundleFixture(k_Tmp.m_Path);
    const Fs::path k_AltLlvm = k_Tmp.m_Path / "alt" / "libLLVM-23.so";
    WriteFile(k_AltLlvm, "llvm-lib-custom-v2");

    const EnvMap k_EmptyEnv;
    const auto k_Layout = DetectHostLayout(k_Tmp.m_Path / "bin" / "agni", true, {}, &k_EmptyEnv);
    Check(k_Layout.has_value(), "layout loaded");
    if (!k_Layout)
    {
        return;
    }

    // P02-06: Invalid mode rejected naming AGNI_TOOLCHAIN_MODE.
    const EnvMap k_BadModeEnv{{"AGNI_TOOLCHAIN_MODE", "magic"}};
    const auto k_BadMode = DetectHostLayout(k_Tmp.m_Path / "bin" / "agni", true, {}, &k_BadModeEnv);
    Check(!k_BadMode.has_value() && k_BadMode.error().m_Reason == ToolchainErrorReason::InvalidMode &&
              k_BadMode.error().m_Source == "AGNI_TOOLCHAIN_MODE",
          "invalid AGNI_TOOLCHAIN_MODE rejected");

    // P02-06: Invalid relative and absent explicit overrides rejected naming env var.
    ToolchainRequest buildReq;
    buildReq.m_Operation = OperationKind::Build;
    buildReq.m_TargetProfile = "linux-x64";

    ResolutionInputs relOv;
    relOv.m_Env["AGNI_CLANG"] = "relative/clang";
    const auto k_RelErr = ResolveToolchainPlan(buildReq, *k_Layout, relOv);
    Check(!k_RelErr.has_value() && k_RelErr.error().m_Reason == ToolchainErrorReason::InvalidOverride &&
              k_RelErr.error().m_Source == "AGNI_CLANG",
          "relative AGNI_CLANG rejected");

    ResolutionInputs absOv;
    absOv.m_Env["AGNI_LLVM_LIBRARY"] = Utf8PathToString(k_Tmp.m_Path / "missing-llvm.so");
    const auto k_AbsErr = ResolveToolchainPlan(buildReq, *k_Layout, absOv);
    Check(!k_AbsErr.has_value() && k_AbsErr.error().m_Reason == ToolchainErrorReason::InvalidOverride &&
              k_AbsErr.error().m_Source == "AGNI_LLVM_LIBRARY",
          "absent AGNI_LLVM_LIBRARY rejected");

    // P02-04: Invalidation layer separation (runner change leaves codegen/link/cheader intact).
    const ResolutionInputs k_BaseIn;
    const auto k_PlanA = ResolveToolchainPlan(buildReq, *k_Layout, k_BaseIn);
    Check(k_PlanA.has_value(), "base bundled plan resolves");

    ToolchainRequest runnerReq = buildReq;
    runnerReq.m_RunnerPath = "/usr/bin/qemu-x86_64";
    const auto k_PlanRunner = ResolveToolchainPlan(runnerReq, *k_Layout, k_BaseIn);
    Check(k_PlanRunner.has_value(), "runner plan resolves");
    if (k_PlanA && k_PlanRunner)
    {
        Check(k_PlanA->m_Identity.m_CodegenKey == k_PlanRunner->m_Identity.m_CodegenKey,
              "runner change preserves codegen key");
        Check(k_PlanA->m_Identity.m_LinkKey == k_PlanRunner->m_Identity.m_LinkKey, "runner change preserves link key");
        Check(k_PlanA->m_Identity.m_RunnerKey != k_PlanRunner->m_Identity.m_RunnerKey,
              "runner change invalidates runner key");
    }

    // P02-05: Daemon worker compatibility check.
    ResolutionInputs customIn;
    customIn.m_Env["AGNI_LLVM_LIBRARY"] = Utf8PathToString(k_AltLlvm);
    const auto k_PlanCustom = ResolveToolchainPlan(buildReq, *k_Layout, customIn);
    Check(k_PlanCustom.has_value() && k_PlanCustom->m_Tools.m_Llvm.m_Provenance == ToolProvenance::Custom,
          "custom LLVM override resolved with Custom provenance");
    if (k_PlanA && k_PlanCustom && k_PlanRunner)
    {
        Check(IsWorkerCompatible(k_PlanA->m_LibraryIdentity, *k_PlanRunner),
              "worker compatible across runner-only change");
        Check(!IsWorkerCompatible(k_PlanA->m_LibraryIdentity, *k_PlanCustom),
              "worker incompatible when LLVM binary/provenance differs");
    }

    // EnvironmentFilter: Bundled mode scrubs implicit compiler search vars, keeps OS essentials.
    const EnvMap k_Ambient{
        {"LIB", "C:\\bad\\lib"},
        {"LIBPATH", "C:\\bad\\libpath"},
        {"INCLUDE", "C:\\bad\\inc"},
        {"CPATH", "/bad/cpath"},
        {"C_INCLUDE_PATH", "/bad/cinc"},
        {"CPLUS_INCLUDE_PATH", "/bad/cppinc"},
        {"OBJC_INCLUDE_PATH", "/bad/objcinc"},
        {"LIBRARY_PATH", "/bad/libpath"},
        {"LD_LIBRARY_PATH", "/bad/ldlib"},
        {"COMPILER_PATH", "/bad/cc"},
        {"GCC_EXEC_PREFIX", "/bad/gcc"},
        {"LINK", "/LIBPATH:bad"},
        {"_LINK_", "/LIBPATH:bad2"},
        {"PKG_CONFIG_PATH", "/bad/pc"},
        {"SystemRoot", "C:\\Windows"},
        {"WINDIR", "C:\\Windows"},
        {"TEMP", "C:\\Temp"},
        {"TMP", "C:\\Temp"},
        {"TMPDIR", "/tmp"},
        {"HOME", "/home/user"},
        {"USERPROFILE", "C:\\Users\\user"},
        {"LANG", "en_US.UTF-8"},
        {"LC_ALL", "C"},
        {"TZ", "UTC"},
        {"PATH", "/ambient/gcc/bin:/usr/bin"},
    };
    const auto k_Filtered = BuildScopedSubprocessEnv(k_Ambient, ToolchainMode::Bundled, {},
                                                     {k_Tmp.m_Path / "lib" / "agni" / "llvm" / "bin"});
    for (const char* bad :
         {"LIB", "LIBPATH", "INCLUDE", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
          "LIBRARY_PATH", "LD_LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX", "LINK", "_LINK_", "PKG_CONFIG_PATH"})
    {
        Check(!k_Filtered.m_EffectiveEnv.contains(bad), std::string("filtered var removed: ") + bad);
    }
    for (const char* good :
         {"SystemRoot", "WINDIR", "TEMP", "TMP", "TMPDIR", "HOME", "USERPROFILE", "LANG", "LC_ALL", "TZ", "PATH"})
    {
        Check(k_Filtered.m_EffectiveEnv.contains(good), std::string("OS essential kept: ") + good);
    }
    Check(k_Filtered.m_EffectiveEnv.at("PATH").find("/ambient/gcc/bin") == std::string::npos,
          "ambient compiler dir removed from PATH in bundled mode");
}

void TestReviewRegressions()
{
    const TempDir k_Tmp("review_reg");
    const std::string k_ManifestText = MakeBundleFixture(k_Tmp.m_Path);
    const auto k_Parsed = ParseHostManifest(k_ManifestText);
    Check(k_Parsed.has_value(), "regression manifest parses");
    if (k_Parsed)
    {
        const auto k_InvRead = Agni::TryReadWholeFile(k_Tmp.m_Path / "host-files.json");
        Check(k_InvRead.has_value(), "read host-files.json");
        if (k_InvRead)
        {
            const auto k_ParsedInv = ParseHostInventory(*k_InvRead);
            Check(k_ParsedInv.has_value(), "parse host-files.json");
            if (k_ParsedInv)
            {
                // Direct VerifyHostInventory with empty rawInventoryBytes must still verify metadata files.
                const auto k_Ok = VerifyHostInventory(k_Tmp.m_Path, *k_Parsed, *k_ParsedInv);
                Check(k_Ok.has_value(), "direct VerifyHostInventory verifies metadata");
            }
        }
    }

    // Numeric major version selection in ResolveResourceDir ("23" > "9") + custom libclang fallback.
    const Fs::path k_CustomPrefix = k_Tmp.m_Path / "custom_llvm";
    const Fs::path k_CustomLibclang = k_CustomPrefix / "bin" / "libclang.so";
    WriteFile(k_CustomLibclang, "custom-libclang");
    Fs::create_directories(k_CustomPrefix / "lib" / "clang" / "9" / "include");
    Fs::create_directories(k_CustomPrefix / "lib" / "clang" / "23" / "include");

    const EnvMap k_EmptyEnv;
    const auto k_Layout = DetectHostLayout(k_Tmp.m_Path / "bin" / "agni", true, {}, &k_EmptyEnv);
    Check(k_Layout.has_value(), "regression layout loaded");
    if (k_Layout)
    {
        ResolvedTool customLibclang;
        customLibclang.m_Role = ToolRole::Libclang;
        customLibclang.m_Path = Fs::canonical(k_CustomLibclang);
        customLibclang.m_Provenance = ToolProvenance::Custom;
        const auto k_Res = ResolveResourceDir(*k_Layout, {}, {}, customLibclang);
        Check(k_Res.has_value() && k_Res->second == ToolProvenance::Custom && k_Res->first.filename() == "23",
              "ResolveResourceDir falls back to custom libclang and picks numeric max 23 > 9");

        // Activated user SDK id enforcement.
        const Fs::path k_UserSdk = k_Tmp.m_Path / "user-sdk";
        const std::string k_EmptyInv = "{\"schema\": 1, \"entries\": []}\n";
        const std::string k_SdkJson = MakeValidTargetSdkJson("linux-x64", "x86_64-unknown-linux-gnu", "sysv", "glibc",
                                                             "x86_64", ComputeSha256Hex(k_EmptyInv));
        WriteFile(k_UserSdk / "files.json", k_EmptyInv);
        WriteFile(k_UserSdk / "target-sdk.json", k_SdkJson);

        const auto* target = LookupTargetProfile("linux-x64");
        ResolutionInputs badIdIn;
        badIdIn.m_ActivatedUserSdkPath = k_UserSdk;
        badIdIn.m_ActivatedUserSdkId = "wrong-sdk-id";
        const auto k_BadId = SelectTargetSdk(*target, *k_Layout, badIdIn, {}, std::nullopt);
        Check(!k_BadId.has_value() && k_BadId.error().m_Reason == ToolchainErrorReason::SdkMismatch,
              "mismatched m_ActivatedUserSdkId rejected");

        // Host manifest sdkSchemas compatibility check.
        HostLayout incompatLayout = *k_Layout;
        Check(incompatLayout.m_Manifest.has_value(), "layout manifest present");
        if (incompatLayout.m_Manifest.has_value())
        {
            incompatLayout.m_Manifest->m_SdkSchemas = {99};
            const auto k_BadSchema = SelectTargetSdk(*target, incompatLayout, {}, {}, std::nullopt);
            Check(!k_BadSchema.has_value() && k_BadSchema.error().m_Reason == ToolchainErrorReason::SdkMismatch,
                  "incompatible SDK schema against host manifest rejected");
        }

        // DeriveLinkFlavor handles abi="gnu" + env="ucrt".
        const Agni::TargetDescription k_WinUcrt{"windows-x64-gnu",        "windows", "x86_64", "gnu", "ucrt",
                                                "x86_64-w64-windows-gnu", 64U,       ""};
        Check(DeriveLinkFlavor(k_WinUcrt) == LinkFlavor::CoffGnu,
              "DeriveLinkFlavor recognizes abi=gnu/env=ucrt as CoffGnu");

        // m_CHeaderKey includes SDK identity/root; m_LinkKey includes Clang and SDK root.
        ToolchainRequest cReq;
        cReq.m_Operation = OperationKind::Build;
        cReq.m_TargetProfile = "linux-x64";
        cReq.m_HasCImports = true;
        const ResolutionInputs k_BundledIn;
        const auto k_BundledPlan = ResolveToolchainPlan(cReq, *k_Layout, k_BundledIn);
        ResolutionInputs userIn;
        userIn.m_ActivatedUserSdkPath = k_UserSdk;
        const auto k_UserPlan = ResolveToolchainPlan(cReq, *k_Layout, userIn);
        Check(k_BundledPlan.has_value() && k_UserPlan.has_value(), "both SDK plans resolve");
        if (k_BundledPlan && k_UserPlan)
        {
            Check(k_BundledPlan->m_Identity.m_CHeaderKey != k_UserPlan->m_Identity.m_CHeaderKey,
                  "m_CHeaderKey distinguishes SDK origin/root");
            Check(k_BundledPlan->m_Identity.m_LinkKey != k_UserPlan->m_Identity.m_LinkKey,
                  "m_LinkKey distinguishes SDK origin/root");
        }
        if (k_BundledPlan)
        {
            ResolvedHostToolchain altClangPlan = *k_BundledPlan;
            altClangPlan.m_Tools.m_Clang.m_SizeBytes += 123;
            const auto k_AltId = ComputeToolchainIdentity(altClangPlan, cReq);
            Check(k_BundledPlan->m_Identity.m_LinkKey != k_AltId.m_LinkKey,
                  "m_LinkKey distinguishes Clang driver identity");
        }
    }
}

} // namespace

auto main() -> int
{
    TestSha256KnownVectors();
    TestHostManifestValidation();
    TestP0202LazyCapabilities();
    TestP0201SdkPrecedenceAndRelocation();
    TestP02040506IdentityWorkerOverridesAndEnv();
    TestReviewRegressions();
    if (Failures() != 0)
    {
        std::cerr << "ToolchainResolverTests FAILED (" << Failures() << " failure(s))\n";
        return 1;
    }
    std::cout << "ToolchainResolverTests OK\n";
    return 0;
}
