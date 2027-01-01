#include "target/TargetPlan.hpp"

#include <algorithm>
#include <cstdlib>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
namespace
{

constexpr uint16_t k_CoffMachineAmd64 = 0x8664U;
constexpr uint16_t k_CoffMachineArm64 = 0xAA64U;
constexpr uint16_t k_ElfMachineX8664 = 62U;
constexpr uint16_t k_ElfMachineAarch64 = 183U;
constexpr uint16_t k_ElfMachineRiscv = 243U;

[[nodiscard]]
auto HostDescriptionFromContext(const HostContext& host) noexcept -> TargetDescription
{
    return TargetDescription{
        host.m_HostProfile.c_str(),
        host.m_HostOs.c_str(),
        host.m_HostArch.c_str(),
        "",
        "",
        "",
        host.m_HostProfile.empty() || host.m_HostProfile == "unsupported" ? 0U : 64U,
        "",
    };
}

[[nodiscard]]
auto ExpectedMachineId(ObjectFormat format, std::string_view arch) noexcept -> uint16_t
{
    switch (format)
    {
    case ObjectFormat::Coff:
        if (arch == "x86_64")
        {
            return k_CoffMachineAmd64;
        }
        if (arch == "aarch64")
        {
            return k_CoffMachineArm64;
        }
        return 0U;
    case ObjectFormat::Elf:
        if (arch == "x86_64")
        {
            return k_ElfMachineX8664;
        }
        if (arch == "aarch64")
        {
            return k_ElfMachineAarch64;
        }
        if (arch == "riscv64")
        {
            return k_ElfMachineRiscv;
        }
        return 0U;
    case ObjectFormat::MachO:
        return 0U;
    }
    std::abort();
}

[[nodiscard]]
auto DefaultInterpreterForTarget(std::string_view os, std::string_view arch, std::string_view env) noexcept
    -> std::string_view
{
    if (os == "linux" && env == "gnu")
    {
        if (arch == "x86_64")
        {
            return "/lib64/ld-linux-x86-64.so.2";
        }
        if (arch == "aarch64")
        {
            return "/lib/ld-linux-aarch64.so.1";
        }
    }
    return {};
}

[[nodiscard]]
auto FoldConflictPath(std::string_view path, bool caseInsensitive) -> std::string
{
    std::string normalized;
    normalized.reserve(path.size());
    for (const char k_Ch : path)
    {
        char out = k_Ch == '\\' ? '/' : k_Ch;
        if (caseInsensitive && out >= 'A' && out <= 'Z')
        {
            out = static_cast<char>(out - 'A' + 'a');
        }
        normalized.push_back(out);
    }
    return normalized;
}

[[nodiscard]]
auto MakeError(TargetErrorReason reason, std::string message, std::string_view target = {}, std::string detail = {})
    -> std::unexpected<TargetError>
{
    return std::unexpected(TargetError{reason, std::move(message), std::string(target), std::move(detail)});
}

} // namespace

auto TargetErrorReasonCode(TargetErrorReason reason) noexcept -> std::string_view
{
    switch (reason)
    {
    case TargetErrorReason::TargetUnknown:
        return "target_unknown";
    case TargetErrorReason::CpuNativeCross:
        return "cpu_native_cross";
    case TargetErrorReason::SdkMissing:
        return "sdk_missing";
    case TargetErrorReason::SdkTargetMismatch:
        return "sdk_target_mismatch";
    case TargetErrorReason::ToolMissing:
        return "tool_missing";
    case TargetErrorReason::RuntimeVariantMissing:
        return "runtime_variant_missing";
    case TargetErrorReason::WrongMachine:
        return "wrong_machine";
    case TargetErrorReason::SysrootIncomplete:
        return "sysroot_incomplete";
    case TargetErrorReason::UnsupportedMode:
        return "unsupported_mode";
    case TargetErrorReason::RunnerMissing:
        return "runner_missing";
    case TargetErrorReason::SdkChanged:
        return "sdk_changed";
    case TargetErrorReason::OutputConflict:
        return "output_conflict";
    case TargetErrorReason::AndroidNdkMissing:
        return "android_ndk_missing";
    case TargetErrorReason::AndroidNdkRevision:
        return "android_ndk_revision";
    case TargetErrorReason::AndroidApiConflict:
        return "android_api_conflict";
    case TargetErrorReason::AndroidAbiMismatch:
        return "android_abi_mismatch";
    case TargetErrorReason::AndroidRuntimeMissing:
        return "android_runtime_missing";
    case TargetErrorReason::AndroidRuntimeAbi:
        return "android_runtime_abi";
    case TargetErrorReason::AndroidLinkInput:
        return "android_link_input";
    case TargetErrorReason::AndroidPageAlignment:
        return "android_page_alignment";
    case TargetErrorReason::AndroidOperationUnsupported:
        return "android_operation_unsupported";
    case TargetErrorReason::AndroidRunnerRequired:
        return "android_runner_required";
    }
    std::abort();
}

auto ParseTargetErrorReason(std::string_view code) noexcept -> std::optional<TargetErrorReason>
{
    if (code == "target_unknown")
    {
        return TargetErrorReason::TargetUnknown;
    }
    if (code == "cpu_native_cross")
    {
        return TargetErrorReason::CpuNativeCross;
    }
    if (code == "sdk_missing")
    {
        return TargetErrorReason::SdkMissing;
    }
    if (code == "sdk_target_mismatch")
    {
        return TargetErrorReason::SdkTargetMismatch;
    }
    if (code == "tool_missing")
    {
        return TargetErrorReason::ToolMissing;
    }
    if (code == "runtime_variant_missing")
    {
        return TargetErrorReason::RuntimeVariantMissing;
    }
    if (code == "wrong_machine")
    {
        return TargetErrorReason::WrongMachine;
    }
    if (code == "sysroot_incomplete")
    {
        return TargetErrorReason::SysrootIncomplete;
    }
    if (code == "unsupported_mode")
    {
        return TargetErrorReason::UnsupportedMode;
    }
    if (code == "runner_missing")
    {
        return TargetErrorReason::RunnerMissing;
    }
    if (code == "sdk_changed")
    {
        return TargetErrorReason::SdkChanged;
    }
    if (code == "output_conflict")
    {
        return TargetErrorReason::OutputConflict;
    }
    if (code == "android_ndk_missing")
    {
        return TargetErrorReason::AndroidNdkMissing;
    }
    if (code == "android_ndk_revision")
    {
        return TargetErrorReason::AndroidNdkRevision;
    }
    if (code == "android_api_conflict")
    {
        return TargetErrorReason::AndroidApiConflict;
    }
    if (code == "android_abi_mismatch")
    {
        return TargetErrorReason::AndroidAbiMismatch;
    }
    if (code == "android_runtime_missing")
    {
        return TargetErrorReason::AndroidRuntimeMissing;
    }
    if (code == "android_runtime_abi")
    {
        return TargetErrorReason::AndroidRuntimeAbi;
    }
    if (code == "android_link_input")
    {
        return TargetErrorReason::AndroidLinkInput;
    }
    if (code == "android_page_alignment")
    {
        return TargetErrorReason::AndroidPageAlignment;
    }
    if (code == "android_operation_unsupported")
    {
        return TargetErrorReason::AndroidOperationUnsupported;
    }
    if (code == "android_runner_required")
    {
        return TargetErrorReason::AndroidRunnerRequired;
    }
    return std::nullopt;
}

auto RuntimeVariantName(RuntimeVariantKind variant) noexcept -> std::string_view
{
    switch (variant)
    {
    case RuntimeVariantKind::O0:
        return "O0";
    case RuntimeVariantKind::O0Trace:
        return "O0_TRACE";
    case RuntimeVariantKind::O2:
        return "O2";
    case RuntimeVariantKind::O2Trace:
        return "O2_TRACE";
    case RuntimeVariantKind::Asan:
        return "ASAN";
    case RuntimeVariantKind::Tsan:
        return "TSAN";
    }
    std::abort();
}

auto ParseRuntimeVariant(std::string_view name) noexcept -> std::optional<RuntimeVariantKind>
{
    if (name == "O0")
    {
        return RuntimeVariantKind::O0;
    }
    if (name == "O0_TRACE")
    {
        return RuntimeVariantKind::O0Trace;
    }
    if (name == "O2")
    {
        return RuntimeVariantKind::O2;
    }
    if (name == "O2_TRACE")
    {
        return RuntimeVariantKind::O2Trace;
    }
    if (name == "ASAN")
    {
        return RuntimeVariantKind::Asan;
    }
    if (name == "TSAN")
    {
        return RuntimeVariantKind::Tsan;
    }
    return std::nullopt;
}

auto DeriveTargetSemantics(const TargetDescription& target, const HostContext& host, bool hasVerifiedSdk,
                           bool hasExplicitRunner) noexcept -> TargetSemantics
{
    TargetSemantics semantics;
    if (target.m_Name != nullptr)
    {
        semantics.m_Profile = target.m_Name;
    }
    if (target.m_Os != nullptr)
    {
        semantics.m_Os = target.m_Os;
    }
    if (target.m_Arch != nullptr)
    {
        semantics.m_Arch = target.m_Arch;
    }
    if (target.m_Abi != nullptr)
    {
        semantics.m_Abi = target.m_Abi;
    }
    if (target.m_Environment != nullptr)
    {
        semantics.m_Environment = target.m_Environment;
    }
    if (target.m_LlvmTriple != nullptr)
    {
        semantics.m_LlvmTriple = target.m_LlvmTriple;
    }
    if (target.m_LlvmDatalayout != nullptr)
    {
        semantics.m_LlvmDatalayout = target.m_LlvmDatalayout;
    }
    semantics.m_DefaultCpu = DefaultTargetCpu(target);
    semantics.m_ObjectFormat = ObjectFormatForTriple(semantics.m_LlvmTriple);
    semantics.m_PointerBits = target.m_PointerBits;

    const TargetDescription k_HostDesc = HostDescriptionFromContext(host);
    semantics.m_IsHost = IsHostTarget(target, k_HostDesc);
    semantics.m_AllowsHostCpu = AllowsHostCpu(target, k_HostDesc);
    semantics.m_CanEmitObject = CanEmitObject(target);
    semantics.m_LinkSupport = ResolveLinkSupport(target, k_HostDesc, hasVerifiedSdk);
    semantics.m_ExecutionSupport = ResolveExecution(target, k_HostDesc, hasExplicitRunner);

    const bool k_Windows = semantics.m_Os == "windows";
    const bool k_Macos = semantics.m_Os == "macos";
    semantics.m_ExecutableSuffix = k_Windows ? ".exe" : "";
    semantics.m_SharedLibraryPrefix = k_Windows ? "" : "lib";
    semantics.m_SharedLibrarySuffix = k_Windows ? ".dll" : (k_Macos ? ".dylib" : ".so");
    semantics.m_StaticLibraryPrefix = k_Windows ? "" : "lib";
    semantics.m_StaticLibrarySuffix = k_Windows ? ".lib" : ".a";
    semantics.m_ObjectSuffix = k_Windows ? ".obj" : ".o";
    semantics.m_ImportLibrarySuffix = k_Windows ? ".lib" : "";
    semantics.m_DebugInfoFormat = k_Windows ? "codeview" : "dwarf";
    semantics.m_DefaultElfInterpreter =
        std::string(DefaultInterpreterForTarget(semantics.m_Os, semantics.m_Arch, semantics.m_Environment));
    semantics.m_ExpectedMachine = ExpectedMachineId(semantics.m_ObjectFormat, semantics.m_Arch);
    semantics.m_NeedsPic = !k_Windows;
    semantics.m_HasComdats = TripleHasComdats(semantics.m_LlvmTriple);
    return semantics;
}

auto ResolveRuntimeVariant(int optLevel, bool traceResources, bool addressSanitizer, bool threadSanitizer) noexcept
    -> std::expected<RuntimeVariantKind, TargetError>
{
    if (addressSanitizer && threadSanitizer)
    {
        return MakeError(TargetErrorReason::UnsupportedMode,
                         "address and thread sanitizers cannot be enabled together");
    }
    if (addressSanitizer)
    {
        return RuntimeVariantKind::Asan;
    }
    if (threadSanitizer)
    {
        return RuntimeVariantKind::Tsan;
    }
    const bool k_Optimized = optLevel > 0;
    if (k_Optimized)
    {
        return traceResources ? RuntimeVariantKind::O2Trace : RuntimeVariantKind::O2;
    }
    return traceResources ? RuntimeVariantKind::O0Trace : RuntimeVariantKind::O0;
}

auto DeriveToolchainRequirements(const TargetRequest& request) noexcept
    -> std::expected<ToolchainRequirements, TargetError>
{
    ToolchainRequirements req;
    req.m_RequiresAddressSanitizer = request.m_AddressSanitizer;
    req.m_RequiresThreadSanitizer = request.m_ThreadSanitizer;
    req.m_RequiresFuzzer = request.m_Fuzzer;

    const auto k_Variant = ResolveRuntimeVariant(request.m_OptLevel, request.m_TraceResources,
                                                 request.m_AddressSanitizer, request.m_ThreadSanitizer);
    if (!k_Variant)
    {
        return std::unexpected(k_Variant.error());
    }
    req.m_RuntimeVariant = *k_Variant;

    const bool k_IsAndroid = request.m_TargetProfile == "android-arm64" || request.m_TargetProfile == "android-x64";
    if (k_IsAndroid)
    {
        if (request.m_Operation == BuildOperation::Run || request.m_Operation == BuildOperation::TestRun)
        {
            return MakeError(TargetErrorReason::AndroidRunnerRequired,
                             "direct run/test-run is unsupported for Android; use an Android device/emulator runner",
                             request.m_TargetProfile);
        }
        if (request.m_Lto || request.m_Fuzzer || request.m_AddressSanitizer || request.m_ThreadSanitizer)
        {
            return MakeError(TargetErrorReason::AndroidOperationUnsupported,
                             "LTO, fuzzer, and sanitizers are unsupported for Android targets",
                             request.m_TargetProfile);
        }
        if (request.m_Operation != BuildOperation::Check && request.m_Operation != BuildOperation::EmitObj &&
            request.m_ArtifactKind != ArtifactKind::StaticLibrary &&
            request.m_ArtifactKind != ArtifactKind::SharedLibrary)
        {
            return MakeError(TargetErrorReason::AndroidOperationUnsupported,
                             "Android supports check, emit-obj, static library, and shared library outputs only",
                             request.m_TargetProfile);
        }
    }
    switch (request.m_Operation)
    {
    case BuildOperation::Check:
        // Pure check needs no SDK, LLVM, linker, runtime, or runner (§3.2).
        return req;

    case BuildOperation::EmitObj:
        // Object emission needs LLVM codegen only; no runtime, SDK, linker, or runner (§3.2).
        req.m_NeedsLlvmCodegen = true;
        return req;

    case BuildOperation::Build:
    case BuildOperation::TestBuild:
    case BuildOperation::Bench:
    case BuildOperation::Fuzz:
    {
        const ArtifactKind k_EffectiveKind =
            request.m_Operation == BuildOperation::TestBuild && request.m_ArtifactKind == ArtifactKind::Executable
                ? ArtifactKind::TestExecutable
                : request.m_ArtifactKind;
        switch (k_EffectiveKind)
        {
        case ArtifactKind::None:
        case ArtifactKind::Object:
            return MakeError(TargetErrorReason::UnsupportedMode,
                             "build operation requires executable, library, or test executable artifact kind",
                             request.m_TargetProfile);
        case ArtifactKind::StaticLibrary:
            if (request.m_Fuzzer)
            {
                return MakeError(TargetErrorReason::UnsupportedMode,
                                 "fuzzer instrumentation requires an executable artifact", request.m_TargetProfile);
            }
            req.m_NeedsLlvmCodegen = true;
            req.m_NeedsSdk = true;
            req.m_NeedsArchiver = true;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsPicRuntime = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsExecutableCrt = false;
            req.m_NeedsLinker = false;
            req.m_NeedsSysroot = false;
            req.m_NeedsTargetLibs = false;
            req.m_NeedsRunner = false;
            return req;
        case ArtifactKind::SharedLibrary:
            if (request.m_Fuzzer)
            {
                return MakeError(TargetErrorReason::UnsupportedMode,
                                 "fuzzer instrumentation requires an executable artifact", request.m_TargetProfile);
            }
            req.m_NeedsLlvmCodegen = true;
            req.m_NeedsSdk = true;
            req.m_NeedsSysroot = true;
            req.m_NeedsTargetLibs = true;
            req.m_NeedsLinker = true;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsPicRuntime = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsExecutableCrt = false;
            req.m_NeedsSharedLink = true;
            req.m_NeedsRunner = false;
            return req;
        case ArtifactKind::Executable:
        case ArtifactKind::TestExecutable:
            req.m_NeedsLlvmCodegen = true;
            req.m_NeedsSdk = true;
            req.m_NeedsSysroot = true;
            req.m_NeedsTargetLibs = true;
            req.m_NeedsLinker = true;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsExecutableCrt = true;
            req.m_NeedsRunner = false;
            return req;
        }
        std::abort();
    }

    case BuildOperation::Run:
    case BuildOperation::TestRun:
    {
        const ArtifactKind k_EffectiveKind =
            request.m_Operation == BuildOperation::TestRun && request.m_ArtifactKind == ArtifactKind::Executable
                ? ArtifactKind::TestExecutable
                : request.m_ArtifactKind;
        if (k_EffectiveKind != ArtifactKind::Executable && k_EffectiveKind != ArtifactKind::TestExecutable)
        {
            return MakeError(TargetErrorReason::UnsupportedMode,
                             "run and test-run operations require an executable or test executable artifact",
                             request.m_TargetProfile);
        }
        req.m_NeedsLlvmCodegen = true;
        req.m_NeedsSdk = true;
        req.m_NeedsSysroot = true;
        req.m_NeedsTargetLibs = true;
        req.m_NeedsLinker = true;
        req.m_NeedsRuntimeObject = true;
        req.m_NeedsBuiltins = true;
        req.m_NeedsExecutableCrt = true;
        req.m_NeedsRunner = true;
        return req;
    }
    }
    std::abort();
}

auto ValidateTargetCpuRequest(const TargetDescription& target, const HostContext& host, std::string_view cpu,
                              const std::vector<std::string>& featureChanges) -> std::expected<void, TargetError>
{
    const TargetDescription k_HostDesc = HostDescriptionFromContext(host);
    if (cpu == "native")
    {
        if (!AllowsHostCpu(target, k_HostDesc))
        {
            return MakeError(TargetErrorReason::CpuNativeCross,
                             "`native` CPU is only supported for the host target (" + host.m_HostProfile + ")",
                             target.m_Name != nullptr ? target.m_Name : "", std::string(cpu));
        }
        // Validate feature changes without delegating "native" to process-global HostTarget().
        const std::string k_FeatureErr = TargetConfigError(target, "", featureChanges);
        if (!k_FeatureErr.empty())
        {
            return MakeError(TargetErrorReason::UnsupportedMode, k_FeatureErr,
                             target.m_Name != nullptr ? target.m_Name : "", std::string(cpu));
        }
        return {};
    }
    const std::string k_Err = TargetConfigError(target, cpu, featureChanges);
    if (!k_Err.empty())
    {
        return MakeError(TargetErrorReason::UnsupportedMode, k_Err, target.m_Name != nullptr ? target.m_Name : "",
                         std::string(cpu));
    }
    return {};
}

auto SelectSdk(const TargetDescription& target, const HostContext& host, const ToolchainRequirements& requirements,
               std::string_view explicitSdkPath) -> std::expected<SdkSelection, TargetError>
{
    SdkSelection selection;
    selection.m_TargetProfile = target.m_Name != nullptr ? target.m_Name : "";

    if (!requirements.m_NeedsSdk)
    {
        selection.m_Mode = SdkSelectionMode::None;
        return selection;
    }

    if (!explicitSdkPath.empty())
    {
        selection.m_Mode = SdkSelectionMode::ExternalDirectory;
        selection.m_RootPath = std::string(explicitSdkPath);
        selection.m_ManifestPath = selection.m_RootPath + "/target-sdk.json";
        return selection;
    }

    const TargetDescription k_HostDesc = HostDescriptionFromContext(host);
    if (AllowsHostCpu(target, k_HostDesc))
    {
        selection.m_Mode = SdkSelectionMode::HostEmbedded;
        return selection;
    }

    return MakeError(TargetErrorReason::SdkMissing,
                     "no target SDK configured for cross target '" + selection.m_TargetProfile + "'",
                     selection.m_TargetProfile);
}

auto PlanArtifactPure(const TargetSemantics& semantics, const ToolchainRequirements& requirements,
                      const TargetRequest& request, bool caseInsensitiveFs) -> std::expected<ArtifactPlan, TargetError>
{
    ArtifactPlan plan;
    if (request.m_Operation == BuildOperation::Check)
    {
        plan.m_Kind = ArtifactKind::None;
        return plan;
    }
    if (request.m_Operation == BuildOperation::EmitObj)
    {
        plan.m_Kind = ArtifactKind::Object;
        plan.m_PrimaryOutput = request.m_OutputPath;
        return plan;
    }

    plan.m_Kind =
        (request.m_Operation == BuildOperation::TestBuild || request.m_Operation == BuildOperation::TestRun) &&
                request.m_ArtifactKind == ArtifactKind::Executable
            ? ArtifactKind::TestExecutable
            : request.m_ArtifactKind;
    plan.m_PrimaryOutput = request.m_OutputPath;
    plan.m_HeaderOutput = request.m_HeaderPath;
    plan.m_NeedsPic = requirements.m_NeedsPicRuntime || semantics.m_NeedsPic;
    plan.m_NeedsExecutableCrt = requirements.m_NeedsExecutableCrt;
    plan.m_NeedsRuntimeObject = requirements.m_NeedsRuntimeObject;
    plan.m_NeedsBuiltins = requirements.m_NeedsBuiltins;
    plan.m_NeedsLinker = requirements.m_NeedsLinker;
    plan.m_NeedsArchiver = requirements.m_NeedsArchiver;

    if (!request.m_ImportLibPath.empty())
    {
        plan.m_ImportLibrary = request.m_ImportLibPath;
    }
    else if (plan.m_Kind == ArtifactKind::SharedLibrary && !semantics.m_ImportLibrarySuffix.empty() &&
             !request.m_OutputPath.empty())
    {
        plan.m_ImportLibrary = request.m_OutputPath + semantics.m_ImportLibrarySuffix;
    }

    if (!request.m_PdbPath.empty())
    {
        plan.m_DebugSidecar = request.m_PdbPath;
    }
    else if (semantics.m_DebugInfoFormat == "codeview" && request.m_DebugLevel > 0 &&
             plan.m_Kind != ArtifactKind::StaticLibrary && !request.m_OutputPath.empty())
    {
        plan.m_DebugSidecar = request.m_OutputPath + ".pdb";
    }

    // Detect primary/secondary output collisions (case-insensitive on Windows).
    std::vector<std::pair<std::string_view, std::string>> outputs;
    if (!plan.m_PrimaryOutput.empty())
    {
        outputs.emplace_back("output", FoldConflictPath(plan.m_PrimaryOutput, caseInsensitiveFs));
    }
    if (!plan.m_ImportLibrary.empty())
    {
        outputs.emplace_back("import_library", FoldConflictPath(plan.m_ImportLibrary, caseInsensitiveFs));
    }
    if (!plan.m_DebugSidecar.empty())
    {
        outputs.emplace_back("debug_sidecar", FoldConflictPath(plan.m_DebugSidecar, caseInsensitiveFs));
    }
    if (!plan.m_HeaderOutput.empty())
    {
        outputs.emplace_back("header", FoldConflictPath(plan.m_HeaderOutput, caseInsensitiveFs));
    }
    for (size_t i = 0; i < outputs.size(); ++i)
    {
        for (size_t j = i + 1; j < outputs.size(); ++j)
        {
            if (outputs[i].second == outputs[j].second)
            {
                return MakeError(TargetErrorReason::OutputConflict,
                                 "artifact outputs collide: " + std::string(outputs[i].first) + " and " +
                                     std::string(outputs[j].first) + " map to '" + outputs[i].second + "'",
                                 semantics.m_Profile, outputs[i].second);
            }
        }
    }

    return plan;
}

auto PlanExecutionPure(const TargetSemantics& semantics, const HostContext& host, std::string_view executablePath,
                       std::string_view explicitRunner, std::string_view sysrootPath, std::string_view interpreter)
    -> std::expected<ExecutionPlan, TargetError>
{
    ExecutionPlan plan;
    plan.m_TargetProfile = semantics.m_Profile;
    plan.m_ExecutablePath = std::string(executablePath);
    plan.m_SysrootPath = std::string(sysrootPath);
    plan.m_Interpreter = std::string(interpreter);

    const TargetDescription k_HostDesc = HostDescriptionFromContext(host);
    const bool k_DirectHost =
        semantics.m_Profile == host.m_HostProfile &&
        AllowsHostCpu(TargetDescription{semantics.m_Profile.c_str(), semantics.m_Os.c_str(), semantics.m_Arch.c_str(),
                                        semantics.m_Abi.c_str(), semantics.m_Environment.c_str(),
                                        semantics.m_LlvmTriple.c_str(), semantics.m_PointerBits,
                                        semantics.m_LlvmDatalayout.c_str()},
                      k_HostDesc);
    if (k_DirectHost)
    {
        plan.m_Mode = ExecutionSupport::Direct;
        return plan;
    }

    std::string runner = std::string(explicitRunner);
    if (runner.empty() && !host.m_ExplicitRunner.empty() && host.m_ExplicitRunnerTarget == semantics.m_Profile)
    {
        runner = host.m_ExplicitRunner;
    }
    if (runner.empty())
    {
        if (semantics.m_Os == "android")
        {
            return MakeError(TargetErrorReason::AndroidRunnerRequired,
                             "no explicit Android device/emulator runner configured for '" + semantics.m_Profile + "'",
                             semantics.m_Profile);
        }
        return MakeError(TargetErrorReason::RunnerMissing,
                         "no explicit execution runner configured for cross target '" + semantics.m_Profile + "'",
                         semantics.m_Profile);
    }

    const bool k_IsQemuRunner = runner == "qemu-user" || runner.starts_with("qemu-");
    if (k_IsQemuRunner)
    {
        if (semantics.m_Os == "android")
        {
            return MakeError(TargetErrorReason::AndroidOperationUnsupported,
                             "qemu-user execution runner is unsupported for Android targets", semantics.m_Profile,
                             runner);
        }
        if (host.m_HostOs != "linux")
        {
            return MakeError(TargetErrorReason::UnsupportedMode,
                             "qemu-user execution runner is supported on Linux hosts only", semantics.m_Profile,
                             runner);
        }
        if (semantics.m_Os != "linux")
        {
            return MakeError(TargetErrorReason::UnsupportedMode,
                             "qemu-user execution runner supports Linux targets only", semantics.m_Profile, runner);
        }
        if (runner == "qemu-user")
        {
            if (semantics.m_Arch.empty())
            {
                return MakeError(TargetErrorReason::UnsupportedMode,
                                 "cannot map qemu-user runner without target architecture", semantics.m_Profile,
                                 runner);
            }
            runner = "qemu-" + semantics.m_Arch;
        }
    }

    plan.m_Mode = ExecutionSupport::Emulator;
    plan.m_RunnerPath = std::move(runner);
    if (semantics.m_Os == "linux" && !sysrootPath.empty())
    {
        plan.m_RunnerPrefixArgs.emplace_back("-L");
        plan.m_RunnerPrefixArgs.emplace_back(sysrootPath);
    }
    return plan;
}

auto VerifyMachineMatchesTarget(const TargetSemantics& semantics, uint16_t observedMachine)
    -> std::expected<void, TargetError>
{
    if (semantics.m_ExpectedMachine == 0U)
    {
        return {};
    }
    if (observedMachine != semantics.m_ExpectedMachine)
    {
        return MakeError(TargetErrorReason::WrongMachine,
                         "object machine id " + std::to_string(observedMachine) + " does not match target '" +
                             semantics.m_Profile + "' expected " + std::to_string(semantics.m_ExpectedMachine),
                         semantics.m_Profile, std::to_string(observedMachine));
    }
    return {};
}

} // namespace Agni
