#include "target/TargetPlan.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "DiagnosticRender.hpp"
#include "driver/link/ToolchainResolver.hpp"
#include "platform/Files.hpp"
#include "Target.hpp"
#include "target/TargetSdkManifest.hpp"

namespace
{

namespace Fs = std::filesystem;

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "Target plan test failed: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}

void WriteFile(const Fs::path& path, std::string_view contents)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    Require(!ec, "failed to create fixture parent directory");
    const auto k_Written = Agni::TryWriteWholeFile(path, contents);
    Require(k_Written.has_value(), "failed to write fixture file");
}

auto MakeHost(std::string_view profile, std::string_view os, std::string_view arch, bool caseInsensitive)
    -> Agni::HostContext
{
    Agni::HostContext host;
    host.m_HostProfile = std::string(profile);
    host.m_HostOs = std::string(os);
    host.m_HostArch = std::string(arch);
    host.m_HasLlvmCodegen = true;
    host.m_HasHostLinker = true;
    host.m_HasHostArchiver = true;
    host.m_HasHostRuntime = true;
    host.m_HasHostAsan = os == "linux";
    host.m_HasHostTsan = os == "linux";
    host.m_HasHostSharedLink = true;
    host.m_CaseInsensitiveFs = caseInsensitive;
    host.m_LlvmVersion = "23.1.1";
    host.m_HostLinkerPath = "ld.lld";
    host.m_HostArchiverPath = "llvm-ar";
    return host;
}

auto MakeDummySha(char hexDigit) -> std::string
{
    return std::string(64U, hexDigit);
}

auto MakeValidManifestJson(std::string_view profile = "linux-arm64",
                           std::string_view triple = "aarch64-unknown-linux-gnu", std::string_view abi = "aapcs64",
                           std::string_view libc = "glibc", std::string_view interp = "/lib/ld-linux-aarch64.so.1",
                           std::string_view runtimeAbi = "1", bool pic = true, std::string_view extraTopLevel = {})
    -> std::string
{
    std::string json = "{";
    json += "\"schema\":1,";
    json += "\"profile\":\"" + std::string(profile) + "\",";
    json += "\"triple\":\"" + std::string(triple) + "\",";
    json += "\"abi\":\"" + std::string(abi) + "\",";
    json += "\"libc\":\"" + std::string(libc) + "\",";
    json += "\"cpu\":\"generic\",";
    json += "\"sysroot\":\"sysroot\",";
    json += "\"interpreter\":\"" + std::string(interp) + "\",";
    json += "\"includeRoots\":[\"sysroot/usr/include\"],";
    json += "\"libraryRoots\":[\"sysroot/usr/lib\"],";
    json += "\"runtimeAbi\":" + std::string(runtimeAbi) + ",";
    json += "\"runtimeVariants\":{";
    json += "\"O0\":{\"path\":\"rt/libagni_rt_o0.o\",\"sha256\":\"" + MakeDummySha('1') +
            "\",\"pic\":" + (pic ? "true" : "false") + "},";
    json += "\"O2\":{\"path\":\"rt/libagni_rt_o2.o\",\"sha256\":\"" + MakeDummySha('2') +
            "\",\"pic\":" + (pic ? "true" : "false") + "}";
    json += "},";
    json += "\"builtins\":{\"path\":\"rt/libagni_builtins.a\",\"sha256\":\"" + MakeDummySha('3') +
            "\",\"pic\":" + (pic ? "true" : "false") + "},";
    json += "\"inventory\":\"files.json\"";
    if (!extraTopLevel.empty())
    {
        json += ',';
        json += extraTopLevel;
    }
    json += '}';
    return json;
}

void TestReasonCodesRoundTrip()
{
    using namespace Agni;
    constexpr std::array<std::pair<TargetErrorReason, std::string_view>, 12> k_Codes = {{
        {TargetErrorReason::TargetUnknown, "target_unknown"},
        {TargetErrorReason::CpuNativeCross, "cpu_native_cross"},
        {TargetErrorReason::SdkMissing, "sdk_missing"},
        {TargetErrorReason::SdkTargetMismatch, "sdk_target_mismatch"},
        {TargetErrorReason::ToolMissing, "tool_missing"},
        {TargetErrorReason::RuntimeVariantMissing, "runtime_variant_missing"},
        {TargetErrorReason::WrongMachine, "wrong_machine"},
        {TargetErrorReason::SysrootIncomplete, "sysroot_incomplete"},
        {TargetErrorReason::UnsupportedMode, "unsupported_mode"},
        {TargetErrorReason::RunnerMissing, "runner_missing"},
        {TargetErrorReason::SdkChanged, "sdk_changed"},
        {TargetErrorReason::OutputConflict, "output_conflict"},
    }};
    for (const auto& [k_Reason, k_Code] : k_Codes)
    {
        Require(TargetErrorReasonCode(k_Reason) == k_Code, "stable reason code string mismatch");
        Require(ParseTargetErrorReason(k_Code) == k_Reason, "reason code parse round-trip mismatch");
    }
    Require(!ParseTargetErrorReason("not_a_real_code").has_value(), "unknown reason code must not parse");
}

void TestFull6x3Matrix()
{
    using namespace Agni;
    const auto k_Targets = TargetDescriptions();
    Require(k_Targets.size() == 6, "expected 6 target profiles");

    const std::array<HostContext, 3> k_Hosts = {
        MakeHost("windows-x64", "windows", "x86_64", true),
        MakeHost("linux-x64", "linux", "x86_64", false),
        MakeHost("linux-arm64", "linux", "aarch64", false),
    };

    constexpr std::array<BuildOperation, 8> k_Ops = {
        BuildOperation::Check,     BuildOperation::EmitObj, BuildOperation::Build, BuildOperation::Run,
        BuildOperation::TestBuild, BuildOperation::TestRun, BuildOperation::Bench, BuildOperation::Fuzz,
    };

    constexpr std::array<ArtifactKind, 5> k_Artifacts = {
        ArtifactKind::Object,        ArtifactKind::Executable,     ArtifactKind::SharedLibrary,
        ArtifactKind::StaticLibrary, ArtifactKind::TestExecutable,
    };

    for (const auto& host : k_Hosts)
    {
        for (const auto& target : k_Targets)
        {
            const bool k_IsHost = host.m_HostProfile == target.m_Name;
            const auto k_Sem = DeriveTargetSemantics(target, host, false, false);
            Require(k_Sem.m_IsHost == k_IsHost, "semantics host flag mismatch");
            Require(k_Sem.m_AllowsHostCpu == k_IsHost, "semantics AllowsHostCpu mismatch");
            Require(k_Sem.m_CanEmitObject, "all 6 profiles must allow object emission");
            Require(k_Sem.m_LinkSupport == (k_IsHost ? LinkSupport::HostNative : LinkSupport::Unavailable),
                    "link support without SDK mismatch");
            Require(k_Sem.m_ExecutionSupport == (k_IsHost ? ExecutionSupport::Direct : ExecutionSupport::Unavailable),
                    "execution support without runner mismatch");

            // Check --cpu=native policy across all 6x3 pairs.
            const auto k_CpuRes = ValidateTargetCpuRequest(target, host, "native", {});
            if (k_IsHost)
            {
                Require(k_CpuRes.has_value(), "--cpu=native must succeed on host target");
            }
            else
            {
                Require(!k_CpuRes.has_value() && k_CpuRes.error().m_Reason == TargetErrorReason::CpuNativeCross,
                        "--cpu=native on foreign target must fail with cpu_native_cross");
            }

            // Matrix over all operations and artifact kinds.
            for (const auto k_Op : k_Ops)
            {
                for (const auto k_Kind : k_Artifacts)
                {
                    TargetRequest req;
                    req.m_TargetProfile = target.m_Name;
                    req.m_Operation = k_Op;
                    req.m_ArtifactKind = k_Kind;
                    req.m_OutputPath = "out/sample";

                    const auto k_ReqRes = DeriveToolchainRequirements(req);
                    if (k_Op == BuildOperation::Check)
                    {
                        Require(k_ReqRes.has_value(), "Check must succeed for all targets");
                        Require(!k_ReqRes->m_NeedsLlvmCodegen && !k_ReqRes->m_NeedsSdk && !k_ReqRes->m_NeedsLinker &&
                                    !k_ReqRes->m_NeedsRuntimeObject && !k_ReqRes->m_NeedsRunner &&
                                    !k_ReqRes->m_NeedsBuiltins && !k_ReqRes->m_NeedsArchiver,
                                "Check must require NO SDK/LLVM/linker/runtime/runner");
                        HostContext bareHost = host;
                        bareHost.m_HasLlvmCodegen = false;
                        bareHost.m_HasHostLinker = false;
                        bareHost.m_HasHostArchiver = false;
                        bareHost.m_HasHostRuntime = false;
                        const auto k_Res = ResolveToolchain(req, bareHost);
                        Require(k_Res.has_value(), "Check must succeed even on bare host without LLVM/SDK/linker");
                        continue;
                    }
                    if (k_Op == BuildOperation::EmitObj)
                    {
                        Require(k_ReqRes.has_value(), "EmitObj must succeed for all targets");
                        Require(k_ReqRes->m_NeedsLlvmCodegen && !k_ReqRes->m_NeedsSdk && !k_ReqRes->m_NeedsLinker &&
                                    !k_ReqRes->m_NeedsRuntimeObject && !k_ReqRes->m_NeedsBuiltins &&
                                    !k_ReqRes->m_NeedsRunner,
                                "EmitObj must require ONLY LLVM codegen");
                        HostContext codegenOnlyHost = host;
                        codegenOnlyHost.m_HasHostLinker = false;
                        codegenOnlyHost.m_HasHostArchiver = false;
                        codegenOnlyHost.m_HasHostRuntime = false;
                        const auto k_Res = ResolveToolchain(req, codegenOnlyHost);
                        Require(k_Res.has_value(), "EmitObj must succeed without runtime/linker/SDK/runner");
                        codegenOnlyHost.m_HasLlvmCodegen = false;
                        const auto k_NoLlvm = ResolveToolchain(req, codegenOnlyHost);
                        Require(!k_NoLlvm.has_value() && k_NoLlvm.error().m_Reason == TargetErrorReason::ToolMissing,
                                "EmitObj must fail with tool_missing when LLVM codegen unavailable");
                        continue;
                    }

                    if (k_Kind == ArtifactKind::Object)
                    {
                        Require(!k_ReqRes.has_value() &&
                                    k_ReqRes.error().m_Reason == TargetErrorReason::UnsupportedMode,
                                "non-EmitObj op with Object artifact must be rejected");
                        continue;
                    }
                    if ((k_Op == BuildOperation::Run || k_Op == BuildOperation::TestRun) &&
                        (k_Kind == ArtifactKind::StaticLibrary || k_Kind == ArtifactKind::SharedLibrary))
                    {
                        Require(!k_ReqRes.has_value() &&
                                    k_ReqRes.error().m_Reason == TargetErrorReason::UnsupportedMode,
                                "Run/TestRun must reject library artifacts");
                        continue;
                    }

                    Require(k_ReqRes.has_value(), "valid op/artifact combination must derive requirements");
                    if (k_Kind == ArtifactKind::StaticLibrary)
                    {
                        Require(k_ReqRes->m_NeedsPicRuntime && k_ReqRes->m_NeedsArchiver &&
                                    !k_ReqRes->m_NeedsExecutableCrt && !k_ReqRes->m_NeedsLinker &&
                                    !k_ReqRes->m_NeedsSysroot && !k_ReqRes->m_NeedsTargetLibs,
                                "StaticLib must need PIC runtime + archiver, NO executable CRT/linker");
                    }
                    else if (k_Kind == ArtifactKind::SharedLibrary)
                    {
                        Require(k_ReqRes->m_NeedsRuntimeObject && k_ReqRes->m_NeedsTargetLibs &&
                                    k_ReqRes->m_NeedsLinker && k_ReqRes->m_NeedsSharedLink &&
                                    k_ReqRes->m_NeedsPicRuntime && !k_ReqRes->m_NeedsExecutableCrt,
                                "SharedLib must need PIC runtime + target libs + shared linker, NO exe CRT");
                    }
                    else
                    {
                        Require(k_ReqRes->m_NeedsRuntimeObject && k_ReqRes->m_NeedsTargetLibs &&
                                    k_ReqRes->m_NeedsLinker && k_ReqRes->m_NeedsExecutableCrt,
                                "Exe/TestExe must need runtime + target libs + linker + exe CRT");
                    }

                    const auto k_Resolved = ResolveToolchain(req, host);
                    if (k_IsHost)
                    {
                        Require(k_Resolved.has_value(), "host native build/run must resolve");
                        if (k_Op == BuildOperation::Run || k_Op == BuildOperation::TestRun)
                        {
                            const auto k_Exec = PlanExecution(*k_Resolved, host, "out/app");
                            Require(k_Exec.has_value() && k_Exec->m_Mode == ExecutionSupport::Direct,
                                    "host Run/TestRun must plan Direct execution");
                        }
                    }
                    else
                    {
                        Require(!k_Resolved.has_value() && k_Resolved.error().m_Reason == TargetErrorReason::SdkMissing,
                                "cross build/run without SDK must fail with sdk_missing");
                    }
                }
            }
        }
    }
}

void TestRuntimeVariantNoSilentFallback()
{
    using namespace Agni;
    const auto k_Host = MakeHost("windows-x64", "windows", "x86_64", true);
    TargetRequest req;
    req.m_TargetProfile = "windows-x64";
    req.m_Operation = BuildOperation::Build;
    req.m_ArtifactKind = ArtifactKind::Executable;
    req.m_AddressSanitizer = true;
    const auto k_NoAsan = ResolveToolchain(req, k_Host);
    Require(!k_NoAsan.has_value() && k_NoAsan.error().m_Reason == TargetErrorReason::RuntimeVariantMissing,
            "missing ASan must fail with runtime_variant_missing, never fall back");

    req.m_AddressSanitizer = false;
    req.m_ThreadSanitizer = true;
    const auto k_NoTsan = ResolveToolchain(req, k_Host);
    Require(!k_NoTsan.has_value() && k_NoTsan.error().m_Reason == TargetErrorReason::RuntimeVariantMissing,
            "missing TSan must fail with runtime_variant_missing, never fall back");

    req.m_AddressSanitizer = true;
    req.m_ThreadSanitizer = true;
    const auto k_Both = DeriveToolchainRequirements(req);
    Require(!k_Both.has_value() && k_Both.error().m_Reason == TargetErrorReason::UnsupportedMode,
            "ASan + TSan together must fail with unsupported_mode");
}

void TestSdkManifestAndInventoryNegativeFixtures()
{
    using namespace Agni;
    const auto& arm64 = *FindTarget("linux-arm64");

    // Baseline valid manifest parses and validates (including optional §5.1 `id`).
    {
        const auto k_Valid = ParseTargetSdkManifest(
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                  "/lib/ld-linux-aarch64.so.1", "1", true, "\"id\":\"agni-sdk-linux-arm64-24.04\""));
        Require(k_Valid.has_value() && k_Valid->m_Id == "agni-sdk-linux-arm64-24.04" && k_Valid->m_RuntimeAbi == "1",
                "valid target-sdk.json with id and integer runtimeAbi must parse");
        Require(ValidateManifestForTarget(*k_Valid, arm64, RuntimeVariantKind::O2).has_value(),
                "valid manifest must pass target validation with default expected runtimeAbi 1");
    }

    // Wrong schema version.
    {
        std::string bad = MakeValidManifestJson();
        const auto k_Pos = bad.find("\"schema\":1");
        bad.replace(k_Pos, 10, "\"schema\":2");
        Require(!ParseTargetSdkManifest(bad).has_value(), "schema != 1 must be rejected");
    }

    // runtimeAbi must be a positive integer (§5.1 lock).
    for (const auto* badRtAbi : {"\"agni-rt-v1\"", "0", "-1", "true", "null"})
    {
        const std::string k_Bad = MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                                        "/lib/ld-linux-aarch64.so.1", badRtAbi, true);
        Require(!ParseTargetSdkManifest(k_Bad).has_value(), "non-positive/non-integer runtimeAbi must be rejected");
    }

    // Duplicate keys (plain and unicode-escaped).
    {
        const std::string k_Dup =
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                  "/lib/ld-linux-aarch64.so.1", "1", true, "\"profile\":\"linux-arm64\"");
        Require(!ParseTargetSdkManifest(k_Dup).has_value(), "duplicate JSON key must be rejected");
        const std::string k_EscDup =
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                  "/lib/ld-linux-aarch64.so.1", "1", true, "\"\\u0070rofile\":\"linux-arm64\"");
        Require(!ParseTargetSdkManifest(k_EscDup).has_value(), "unicode-escaped duplicate JSON key must be rejected");
    }

    // Unsupported mandatory extension vs allowed optional extension.
    {
        const std::string k_Mand =
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                  "/lib/ld-linux-aarch64.so.1", "1", true, "\"mandatoryExtensions\":[\"future-v9\"]");
        const auto k_Res = ParseTargetSdkManifest(k_Mand);
        Require(!k_Res.has_value() && k_Res.error().m_Reason == TargetErrorReason::UnsupportedMode,
                "unsupported mandatory extension must fail with unsupported_mode");

        const std::string k_Opt =
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc",
                                  "/lib/ld-linux-aarch64.so.1", "1", true, "\"optionalExtensions\":[\"future-opt\"]");
        Require(ParseTargetSdkManifest(k_Opt).has_value(), "unknown optional extension must be allowed");
    }

    // Path traversal, absolute paths, drive letters, backslashes, bad Windows names.
    constexpr std::array<std::string_view, 14> k_BadPaths = {
        "",
        "../outside",
        "sysroot/../../escape",
        "/etc/passwd",
        "\\windows\\system32",
        "C:/Windows/System32",
        "sysroot\\usr\\lib",
        "sysroot//lib",
        "sysroot/./lib",
        "sysroot/",
        "sysroot/CON",
        "sysroot/nul.txt",
        "sysroot/bad:name",
        "sysroot/trailing.",
    };
    for (const auto k_Bad : k_BadPaths)
    {
        Require(!ValidateSdkRelativePath(k_Bad).has_value(), "invalid SDK relative path must be rejected");
    }

    // Trailing space check.
    Require(!ValidateSdkRelativePath("sysroot/trailing ").has_value(), "trailing space segment must be rejected");
    Require(ValidateSdkRelativePath("sysroot/usr/lib/libc.so.6").has_value(), "valid relative path must pass");

    // Symlink escape checks.
    Require(!ValidateSymlinkTargetInsideRoot("sysroot/usr/lib/x.so", "/lib/x.so").has_value(),
            "absolute symlink must be rejected");
    Require(!ValidateSymlinkTargetInsideRoot("sysroot/usr/lib/x.so", "../../../../etc/passwd").has_value(),
            "escaping relative symlink must be rejected");
    Require(!ValidateSymlinkTargetInsideRoot("a/b", "../../a/c").has_value(),
            "symlink escaping root mid-traversal must be rejected");
    Require(!ValidateSymlinkTargetInsideRoot("a/b", "../..").has_value(),
            "symlink resolving to SDK root must be rejected");
    Require(ValidateSymlinkTargetInsideRoot("sysroot/usr/lib/x.so", "../share/x.so").has_value(),
            "internal relative symlink must be accepted");

    // Case-folding collisions (critical for Windows).
    {
        const std::vector<std::string> k_Collide = {"include/Foo.h", "include/foo.h"};
        Require(!CheckPathCaseCollisions(k_Collide).has_value(), "Windows case-folding collision must be rejected");

        const std::string k_InvCollide =
            "{\"schema\":1,\"files\":["
            "{\"path\":\"sysroot/usr/include/Net.h\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
            MakeDummySha('a') +
            "\"},"
            "{\"path\":\"sysroot/usr/include/net.h\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
            MakeDummySha('b') + "\"}]}";
        Require(!ParseTargetSdkInventory(k_InvCollide).has_value(),
                "inventory with Windows case collision must be rejected");

        // Directory-prefix case collision (Usr/a.h vs usr/b.h).
        const std::vector<std::string> k_DirCollide = {"Usr/a.h", "usr/b.h"};
        Require(!CheckPathCaseCollisions(k_DirCollide).has_value(),
                "Windows directory-prefix case collision must be rejected");
        const std::string k_InvDirCollide = "{\"schema\":1,\"files\":["
                                            "{\"path\":\"sysroot/Usr/a.h\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
                                            MakeDummySha('a') +
                                            "\"},"
                                            "{\"path\":\"sysroot/usr/b.h\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
                                            MakeDummySha('b') + "\"}]}";
        Require(!ParseTargetSdkInventory(k_InvDirCollide).has_value(),
                "inventory with directory-prefix case collision must be rejected");
    }

    // File vs parent directory conflict in files.json.
    {
        const std::string k_PrefixConflict = "{\"schema\":1,\"files\":["
                                             "{\"path\":\"sysroot/a\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
                                             MakeDummySha('a') +
                                             "\"},"
                                             "{\"path\":\"sysroot/a/b\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
                                             MakeDummySha('b') + "\"}]}";
        Require(!ParseTargetSdkInventory(k_PrefixConflict).has_value(),
                "inventory file/directory prefix conflict must be rejected");
    }

    // Wrong target tuple, wrong runtimeAbi, missing variant, missing Linux interpreter.
    {
        const auto k_Manifest = ParseTargetSdkManifest(MakeValidManifestJson());
        Require(k_Manifest.has_value(), "valid manifest expected");

        const auto k_WrongTarget = ValidateManifestForTarget(*k_Manifest, *FindTarget("linux-x64"));
        Require(!k_WrongTarget.has_value() && k_WrongTarget.error().m_Reason == TargetErrorReason::SdkTargetMismatch,
                "wrong target profile must fail with sdk_target_mismatch");

        const auto k_WrongAbi = ValidateManifestForTarget(*k_Manifest, arm64, std::nullopt, "999");
        Require(!k_WrongAbi.has_value() && k_WrongAbi.error().m_Reason == TargetErrorReason::SdkTargetMismatch,
                "wrong runtimeAbi must fail with sdk_target_mismatch");

        const auto k_MissingVar = ValidateManifestForTarget(*k_Manifest, arm64, RuntimeVariantKind::Asan);
        Require(!k_MissingVar.has_value() && k_MissingVar.error().m_Reason == TargetErrorReason::RuntimeVariantMissing,
                "missing requested runtime variant must fail with runtime_variant_missing");

        // Exact-case inventory lookup: mismatched casing must fail (Linux safety).
        const std::string k_CaseMismatchInv =
            "{\"schema\":1,\"files\":["
            "{\"path\":\"RT/libagni_rt_o0.o\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
            MakeDummySha('1') +
            "\"},"
            "{\"path\":\"RT/libagni_rt_o2.o\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
            MakeDummySha('2') +
            "\"},"
            "{\"path\":\"RT/libagni_builtins.a\",\"kind\":\"file\",\"size\":1,\"sha256\":\"" +
            MakeDummySha('3') + "\"}]}";
        const auto k_ParsedInv = ParseTargetSdkInventory(k_CaseMismatchInv);
        Require(k_ParsedInv.has_value(), "case-mismatched inventory itself parses");
        const auto k_CaseLookup =
            ValidateManifestForTarget(*k_Manifest, arm64, RuntimeVariantKind::O0, "1", &(*k_ParsedInv));
        Require(!k_CaseLookup.has_value() && k_CaseLookup.error().m_Reason == TargetErrorReason::SysrootIncomplete,
                "inventory lookup must require exact case match");

        const auto k_NoInterp = ParseTargetSdkManifest(
            MakeValidManifestJson("linux-arm64", "aarch64-unknown-linux-gnu", "aapcs64", "glibc", "", "1", true));
        Require(k_NoInterp.has_value(), "manifest parses before target-specific interp check");
        const auto k_InterpCheck = ValidateManifestForTarget(*k_NoInterp, arm64);
        Require(!k_InterpCheck.has_value() && k_InterpCheck.error().m_Reason == TargetErrorReason::SysrootIncomplete,
                "Linux glibc manifest without interpreter must fail with sysroot_incomplete");
    }
}

void TestRealDiskSdkVerificationAndExecution(const Fs::path& workDir)
{
    using namespace Agni;
    std::error_code ec;
    Fs::remove_all(workDir, ec);
    const Fs::path k_SdkRoot = workDir / "linux-arm64-sdk";
    const Fs::path k_Sysroot = k_SdkRoot / "sysroot";
    const Fs::path k_Inc = k_Sysroot / "usr/include";
    const Fs::path k_Lib = k_Sysroot / "usr/lib";
    Fs::create_directories(k_Inc, ec);
    Fs::create_directories(k_Lib, ec);
    Require(!ec, "failed to create SDK fixture dirs");

    const std::string k_RtO0Bytes = "FAKE_ARM64_RT_O0_PIC_BYTES";
    const std::string k_RtO2Bytes = "FAKE_ARM64_RT_O2_PIC_BYTES";
    const std::string k_BuiltinsBytes = "FAKE_ARM64_BUILTINS_PIC_BYTES";
    const std::string k_HeaderBytes = "/* stdlib header */\n";

    WriteFile(k_SdkRoot / "rt/libagni_rt_o0.o", k_RtO0Bytes);
    WriteFile(k_SdkRoot / "rt/libagni_rt_o2.o", k_RtO2Bytes);
    WriteFile(k_SdkRoot / "rt/libagni_builtins.a", k_BuiltinsBytes);
    WriteFile(k_Inc / "stdint.h", k_HeaderBytes);

    const std::string k_O0Sha = Sha256Hex(k_RtO0Bytes);
    const std::string k_O2Sha = Sha256Hex(k_RtO2Bytes);
    const std::string k_BuiltinsSha = Sha256Hex(k_BuiltinsBytes);
    const std::string k_HeaderSha = Sha256Hex(k_HeaderBytes);

    const std::string k_InvJson = "{\"schema\":1,\"files\":["
                                  "{\"path\":\"rt/libagni_rt_o0.o\",\"kind\":\"file\",\"size\":" +
                                  std::to_string(k_RtO0Bytes.size()) + ",\"sha256\":\"" + k_O0Sha +
                                  "\"},"
                                  "{\"path\":\"rt/libagni_rt_o2.o\",\"kind\":\"file\",\"size\":" +
                                  std::to_string(k_RtO2Bytes.size()) + ",\"sha256\":\"" + k_O2Sha +
                                  "\"},"
                                  "{\"path\":\"rt/libagni_builtins.a\",\"kind\":\"file\",\"size\":" +
                                  std::to_string(k_BuiltinsBytes.size()) + ",\"sha256\":\"" + k_BuiltinsSha +
                                  "\"},"
                                  "{\"path\":\"sysroot/usr/include/stdint.h\",\"kind\":\"file\",\"size\":" +
                                  std::to_string(k_HeaderBytes.size()) + ",\"sha256\":\"" + k_HeaderSha +
                                  "\"}"
                                  "]}";
    const std::string k_InvSha = Sha256Hex(k_InvJson);
    WriteFile(k_SdkRoot / "files.json", k_InvJson);

    const std::string k_ManifestJson =
        "{\"schema\":1,\"profile\":\"linux-arm64\",\"triple\":\"aarch64-unknown-linux-gnu\","
        "\"abi\":\"aapcs64\",\"libc\":\"glibc\",\"cpu\":\"generic\",\"sysroot\":\"sysroot\","
        "\"interpreter\":\"/lib/ld-linux-aarch64.so.1\","
        "\"includeRoots\":[\"sysroot/usr/include\"],\"libraryRoots\":[\"sysroot/usr/lib\"],"
        "\"runtimeAbi\":1,"
        "\"runtimeVariants\":{"
        "\"O0\":{\"path\":\"rt/libagni_rt_o0.o\",\"sha256\":\"" +
        k_O0Sha +
        "\",\"pic\":true},"
        "\"O2\":{\"path\":\"rt/libagni_rt_o2.o\",\"sha256\":\"" +
        k_O2Sha +
        "\",\"pic\":true}},"
        "\"builtins\":{\"path\":\"rt/libagni_builtins.a\",\"sha256\":\"" +
        k_BuiltinsSha +
        "\",\"pic\":true},"
        "\"inventory\":\"files.json\",\"inventorySha256\":\"" +
        k_InvSha + "\"}";
    WriteFile(k_SdkRoot / "target-sdk.json", k_ManifestJson);

    const auto& arm64 = *FindTarget("linux-arm64");
    const auto k_Loaded = LoadAndVerifyTargetSdk(k_SdkRoot, arm64, RuntimeVariantKind::O2);
    Require(k_Loaded.has_value(), "real disk SDK verification must succeed");
    Require(CheckSdkStamp(*k_Loaded, k_Loaded->m_ProvenanceStamp).has_value(), "matching stamp must pass");
    const auto k_BadStamp = CheckSdkStamp(*k_Loaded, "deadbeef");
    Require(!k_BadStamp.has_value() && k_BadStamp.error().m_Reason == TargetErrorReason::SdkChanged,
            "mismatched stamp must fail with sdk_changed");

    // Cross resolve from Windows x64 host and Linux x64 host.
    const auto k_WinHost = MakeHost("windows-x64", "windows", "x86_64", true);
    const auto k_LinuxHost = MakeHost("linux-x64", "linux", "x86_64", false);
    TargetRequest req;
    req.m_TargetProfile = "linux-arm64";
    req.m_Operation = BuildOperation::Build;
    req.m_ArtifactKind = ArtifactKind::Executable;
    req.m_OptLevel = 2;
    req.m_SdkPath = k_SdkRoot.string();
    req.m_OutputPath = (workDir / "app").string();

    const auto k_Resolved = ResolveToolchain(req, k_WinHost);
    Require(k_Resolved.has_value(), "cross resolve with verified disk SDK must succeed");
    Require(k_Resolved->m_IsCrossCompile && k_Resolved->m_Runtime.m_FromExternalSdk && k_Resolved->m_Runtime.m_IsPic,
            "cross resolved toolchain flags mismatch");
    Require(k_Resolved->m_Interpreter == "/lib/ld-linux-aarch64.so.1", "interpreter mismatch");

    // Run without explicit runner -> runner_missing (never silent fallback).
    req.m_Operation = BuildOperation::Run;
    const auto k_NoRunner = ResolveToolchain(req, k_WinHost);
    Require(!k_NoRunner.has_value() && k_NoRunner.error().m_Reason == TargetErrorReason::RunnerMissing,
            "cross Run without explicit runner must fail with runner_missing");

    // qemu-user / qemu-aarch64 MUST be refused on Windows host (UnsupportedMode).
    req.m_RunnerPath = "qemu-user";
    const auto k_WinQemu = ResolveToolchain(req, k_WinHost);
    Require(!k_WinQemu.has_value() && k_WinQemu.error().m_Reason == TargetErrorReason::UnsupportedMode,
            "qemu-user on Windows host must fail with unsupported_mode");

    // On Linux host, qemu-user maps to qemu-aarch64 with -L <sysroot>.
    const auto k_WithRunner = ResolveToolchain(req, k_LinuxHost);
    Require(k_WithRunner.has_value(), "cross Run with explicit qemu-user on Linux host must succeed");
    const auto k_Exec = PlanExecution(*k_WithRunner, k_LinuxHost, req.m_OutputPath, req.m_RunnerPath);
    Require(k_Exec.has_value() && k_Exec->m_Mode == ExecutionSupport::Emulator &&
                k_Exec->m_RunnerPath == "qemu-aarch64" && k_Exec->m_RunnerPrefixArgs.size() == 2 &&
                k_Exec->m_RunnerPrefixArgs[0] == "-L",
            "explicit qemu-user execution plan must map to qemu-aarch64 and pass -L <sysroot>");

    // Artifact output conflict detection (case-insensitive on Windows host).
    TargetRequest conflictReq;
    conflictReq.m_TargetProfile = "windows-x64";
    conflictReq.m_Operation = BuildOperation::Build;
    conflictReq.m_ArtifactKind = ArtifactKind::SharedLibrary;
    conflictReq.m_OutputPath = "out/MyLib.dll";
    conflictReq.m_ImportLibPath = "out/mylib.dll";
    const auto k_WinSem = DeriveTargetSemantics(*FindTarget("windows-x64"), k_WinHost);
    const auto k_WinReqs = DeriveToolchainRequirements(conflictReq);
    Require(k_WinReqs.has_value(), "shared lib reqs expected");
    const auto k_Conflict = PlanArtifactPure(k_WinSem, *k_WinReqs, conflictReq, true);
    Require(!k_Conflict.has_value() && k_Conflict.error().m_Reason == TargetErrorReason::OutputConflict,
            "case-insensitive output conflict on Windows must fail with output_conflict");

    // Machine ID verification.
    const auto k_ArmSem = DeriveTargetSemantics(arm64, k_WinHost, true, false);
    Require(VerifyMachineMatchesTarget(k_ArmSem, 183U).has_value(), "EM_AARCH64 must match linux-arm64");
    const auto k_WrongMach = VerifyMachineMatchesTarget(k_ArmSem, 62U);
    Require(!k_WrongMach.has_value() && k_WrongMach.error().m_Reason == TargetErrorReason::WrongMachine,
            "EM_X86_64 must fail with wrong_machine for linux-arm64");

    // Tamper with a verified SDK file on disk -> sdk_changed.
    WriteFile(k_SdkRoot / "rt/libagni_rt_o2.o", "TAMPERED_ARM64_RT_O2_BYTES");
    const auto k_Tampered = LoadAndVerifyTargetSdk(k_SdkRoot, arm64, RuntimeVariantKind::O2);
    Require(!k_Tampered.has_value() && k_Tampered.error().m_Reason == TargetErrorReason::SdkChanged,
            "tampered SDK file must fail with sdk_changed");

    // Symlink integrity checks: non-symlink file disguised as symlink entry must fail.
    {
        const Fs::path k_FakeLinkRoot = workDir / "linux-arm64-sdk-fakelink";
        Fs::remove_all(k_FakeLinkRoot, ec);
        Fs::create_directories(k_FakeLinkRoot / "rt", ec);
        Fs::create_directories(k_FakeLinkRoot / "sysroot/usr/include", ec);
        Fs::create_directories(k_FakeLinkRoot / "sysroot/usr/lib", ec);
        WriteFile(k_FakeLinkRoot / "rt/libagni_rt_o0.o", k_RtO0Bytes);
        WriteFile(k_FakeLinkRoot / "rt/libagni_rt_o2.o", k_RtO2Bytes);
        WriteFile(k_FakeLinkRoot / "rt/libagni_builtins.a", k_BuiltinsBytes);
        WriteFile(k_FakeLinkRoot / "sysroot/usr/include/stdint.h", k_HeaderBytes);
        WriteFile(k_FakeLinkRoot / "sysroot/usr/lib/alias.so", "REGULAR_FILE_NOT_SYMLINK");

        const std::string k_FakeInv =
            "{\"schema\":1,\"files\":["
            "{\"path\":\"rt/libagni_rt_o0.o\",\"kind\":\"file\",\"size\":" +
            std::to_string(k_RtO0Bytes.size()) + ",\"sha256\":\"" + k_O0Sha +
            "\"},"
            "{\"path\":\"rt/libagni_rt_o2.o\",\"kind\":\"file\",\"size\":" +
            std::to_string(k_RtO2Bytes.size()) + ",\"sha256\":\"" + k_O2Sha +
            "\"},"
            "{\"path\":\"rt/libagni_builtins.a\",\"kind\":\"file\",\"size\":" +
            std::to_string(k_BuiltinsBytes.size()) + ",\"sha256\":\"" + k_BuiltinsSha +
            "\"},"
            "{\"path\":\"sysroot/usr/lib/alias.so\",\"kind\":\"symlink\",\"linkTarget\":\"../include/stdint.h\"}]}";
        WriteFile(k_FakeLinkRoot / "files.json", k_FakeInv);
        const std::string k_FakeManifest =
            "{\"schema\":1,\"profile\":\"linux-arm64\",\"triple\":\"aarch64-unknown-linux-gnu\","
            "\"abi\":\"aapcs64\",\"libc\":\"glibc\",\"cpu\":\"generic\",\"sysroot\":\"sysroot\","
            "\"interpreter\":\"/lib/ld-linux-aarch64.so.1\","
            "\"includeRoots\":[\"sysroot/usr/include\"],\"libraryRoots\":[\"sysroot/usr/lib\"],"
            "\"runtimeAbi\":1,"
            "\"runtimeVariants\":{"
            "\"O0\":{\"path\":\"rt/libagni_rt_o0.o\",\"sha256\":\"" +
            k_O0Sha +
            "\",\"pic\":true},"
            "\"O2\":{\"path\":\"rt/libagni_rt_o2.o\",\"sha256\":\"" +
            k_O2Sha +
            "\",\"pic\":true}},"
            "\"builtins\":{\"path\":\"rt/libagni_builtins.a\",\"sha256\":\"" +
            k_BuiltinsSha +
            "\",\"pic\":true},"
            "\"inventory\":\"files.json\",\"inventorySha256\":\"" +
            Sha256Hex(k_FakeInv) + "\"}";
        WriteFile(k_FakeLinkRoot / "target-sdk.json", k_FakeManifest);
        const auto k_FakeRes = LoadAndVerifyTargetSdk(k_FakeLinkRoot, arm64, RuntimeVariantKind::O2);
        Require(!k_FakeRes.has_value() && k_FakeRes.error().m_Reason == TargetErrorReason::SysrootIncomplete,
                "regular file disguised as symlink entry must fail with sysroot_incomplete");

        // If the OS allows unprivileged symlinks, also test raw symlink target tampering.
        Fs::remove(k_FakeLinkRoot / "sysroot/usr/lib/alias.so", ec);
        Fs::create_symlink("../include/other.h", k_FakeLinkRoot / "sysroot/usr/lib/alias.so", ec);
        if (!ec)
        {
            WriteFile(k_FakeLinkRoot / "sysroot/usr/include/other.h", "other");
            const auto k_TamperLinkRes = LoadAndVerifyTargetSdk(k_FakeLinkRoot, arm64, RuntimeVariantKind::O2);
            Require(!k_TamperLinkRes.has_value() && k_TamperLinkRes.error().m_Reason == TargetErrorReason::SdkChanged,
                    "tampered raw symlink target must fail with sdk_changed");
        }
    }

    // Unknown target profile -> target_unknown.
    TargetRequest unknownReq;
    unknownReq.m_TargetProfile = "plan9-vax";
    const auto k_Unknown = ResolveToolchain(unknownReq, k_WinHost);
    Require(!k_Unknown.has_value() && k_Unknown.error().m_Reason == TargetErrorReason::TargetUnknown,
            "unknown target profile must fail with target_unknown");
}

void TestSyntheticFuturePlatformQualifier()
{
    using namespace Agni;
    // §12.2.1: synthetic future platform outside built-in catalog verifies no hardcoded 6-target assumptions.
    const TargetDescription k_Future{"linux-riscv64",
                                     "linux",
                                     "riscv64",
                                     "lp64d",
                                     "gnu",
                                     "riscv64-unknown-linux-gnu",
                                     64,
                                     "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"};
    const auto k_Host = MakeHost("linux-x64", "linux", "x86_64", false);
    const auto k_Sem = DeriveTargetSemantics(k_Future, k_Host, true, true);
    Require(k_Sem.m_Profile == "linux-riscv64" && k_Sem.m_ObjectFormat == ObjectFormat::Elf &&
                k_Sem.m_ExpectedMachine == 243U && k_Sem.m_NeedsPic && !k_Sem.m_IsHost && !k_Sem.m_AllowsHostCpu &&
                k_Sem.m_CanEmitObject && k_Sem.m_DefaultCpu == "generic" &&
                k_Sem.m_LinkSupport == LinkSupport::ExternalSdk &&
                k_Sem.m_ExecutionSupport == ExecutionSupport::Emulator,
            "synthetic future platform semantics mismatch");
    Require(VerifyMachineMatchesTarget(k_Sem, 243U).has_value(), "EM_RISCV must match synthetic linux-riscv64");
    const auto k_Wrong = VerifyMachineMatchesTarget(k_Sem, 183U);
    Require(!k_Wrong.has_value() && k_Wrong.error().m_Reason == TargetErrorReason::WrongMachine,
            "EM_AARCH64 must fail for synthetic linux-riscv64");

    const std::string k_FutureManifestJson = MakeValidManifestJson(
        "linux-riscv64", "riscv64-unknown-linux-gnu", "lp64d", "glibc", "/lib/ld-linux-riscv64-lp64d.so.1", "1", true);
    const auto k_FutureManifest = ParseTargetSdkManifest(k_FutureManifestJson);
    Require(k_FutureManifest.has_value(), "synthetic future platform manifest must parse");
    Require(ValidateManifestForTarget(*k_FutureManifest, k_Future, RuntimeVariantKind::O2).has_value(),
            "synthetic future platform manifest must validate against matching descriptor");

    const auto k_NoRunner =
        PlanExecutionPure(k_Sem, k_Host, "out/rv", "", "/rv/sysroot", "/lib/ld-linux-riscv64-lp64d.so.1");
    Require(!k_NoRunner.has_value() && k_NoRunner.error().m_Reason == TargetErrorReason::RunnerMissing,
            "synthetic future target without runner must fail with runner_missing");
    const auto k_Qemu =
        PlanExecutionPure(k_Sem, k_Host, "out/rv", "qemu-user", "/rv/sysroot", "/lib/ld-linux-riscv64-lp64d.so.1");
    Require(k_Qemu.has_value() && k_Qemu->m_Mode == ExecutionSupport::Emulator &&
                k_Qemu->m_RunnerPath == "qemu-riscv64",
            "synthetic future target with qemu-user must map to qemu-riscv64");
}

} // namespace

auto main(int argc, const char* const* argv) -> int
{
    const Fs::path k_WorkDir = argc > 1 ? Fs::path(argv[1]) : (Fs::temp_directory_path() / "agni-target-plan-tests");
    TestReasonCodesRoundTrip();
    TestFull6x3Matrix();
    TestRuntimeVariantNoSilentFallback();
    TestSdkManifestAndInventoryNegativeFixtures();
    TestRealDiskSdkVerificationAndExecution(k_WorkDir);
    TestSyntheticFuturePlatformQualifier();
    std::puts("Target plan tests passed.");
    return 0;
}
