#include "driver/FilePlan.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include "backend/llvm/Targets.hpp"
#include "base/Hash.hpp"
#include "cli/Runner.hpp"
#include "cli/TargetDoctor.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileRequest.hpp"
#include "lowering/api/Options.hpp"
#include "model/LanguageMode.hpp"
#include "modules/SourcePlan.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "RuntimeEmbed.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

void FilePlan::ResolveNativeCpu()
{
    if (m_Build.m_Cpu != "native")
    {
        return;
    }
    ReadLlvmHostCpu(m_Build.m_ResolvedCpu, m_Build.m_ResolvedFeatures);
    if (m_Build.m_ResolvedCpu.empty())
    {
        m_Build.m_ResolvedCpu = DefaultTargetCpu(*m_Selected);
    }
}

FilePlan::FilePlan(FileRequest& request, Source& source)
    : m_Library(!request.m_LibraryKind.empty()), m_Selected(FindTarget(request.m_Target)),
      m_Build(ConfigureTarget(request, source))
{
    if (!m_Ok)
    {
        return;
    }
    if (!CheckSanitizers(request, source) || !ResolveObjectKeys(request, source) || !ResolvePgo(request, source) ||
        !SelectRuntime(request, source))
    {
        m_Ok = false;
        return;
    }
    m_Triple = m_Selected->m_LlvmTriple;
    if (!ReadSourcePlan(request, source))
    {
        m_Ok = false;
        return;
    }
    m_Option = OptOption(request.m_OptLevel);
    m_DebugName = request.m_DebugLevel == LoweringOptions::Debug::Full    ? "full"
                  : request.m_DebugLevel == LoweringOptions::Debug::Lines ? "lines"
                                                                          : "none";
    const bool k_ForceLlvmEmit = request.m_EmitLlvm || request.m_Coverage || request.HasEmitKind("llvm-ir") ||
                                 request.HasEmitKind("asm") || m_HotReload;
    m_BackendKey = ResolveBackendKey(request.m_Backend, m_Option, m_DebugName, !request.m_Sanitize.empty(),
                                     request.m_LibraryKind, *m_Selected, k_ForceLlvmEmit);

    for (const auto& [k_From, k_To] : request.m_Remap)
    {
        m_RemapText += k_From;
        m_RemapText += '=';
        m_RemapText += k_To;
        m_RemapText += '\n';
    }
}

auto FilePlan::ConfigureTarget(FileRequest& request, Source& source) -> BuildConfig
{
    const auto k_Fail = [&](std::string code, std::string message) -> BuildConfig
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        m_Ok = false;
        return {};
    };
    if (!m_Selected)
    {
        return k_Fail("E0901", "unknown target profile '" + request.m_Target + "'");
    }
    if (request.m_Profile == "release")
    {
        request.m_Release = true;
    }
    if (request.m_HotReload && request.m_Release)
    {
        return k_Fail("E0005", "--hot-reload is dev-only and cannot be used with --release");
    }
    m_HotReload = request.m_HotReload || request.HasEmitKind("dylib");
    if (m_HotReload)
    {
        if (request.m_LibraryKind == "static")
        {
            return k_Fail("E0005", "--hot-reload / --emit=dylib cannot be combined with --lib static");
        }
        m_Library = true;
        if (request.m_LibraryKind.empty())
        {
            request.m_LibraryKind = "reloadable";
        }
    }
    if (request.m_OptLevel < 0)
    {
        request.m_OptLevel = request.m_Release ? 2 : 0;
    }
    // P2 a6: every code-generation choice (CGU strategy + copies, runtime
    // variant, keys, recipe) follows the level, not the profile.
    m_Optimize = request.m_OptLevel > 0;
    if (request.m_Lto == "thin" && !request.m_Json)
    {
        std::cerr << "warning: --lto=thin runs full LTO (alias for --lto=full until true "
                     "ThinLTO ships)\n";
    }
    m_ThinLto = (request.m_Lto == "full" || request.m_Lto == "thin") && m_Optimize;
    m_LtoKey = m_ThinLto ? std::string("full") : std::string();
    m_DevSharedDepsActive = ResolveDevSharedDeps(request.m_DevSharedDepsFlag, request.m_OptLevel, request.m_LibraryKind,
                                                 request.m_Sanitize, request.m_NoIncremental, false, *m_Selected);
    if (request.m_Cpu == "native" && !Cli::AllowsHostCpu(*m_Selected))
    {
        return k_Fail("E0005", "--cpu=native is unavailable for foreign target '" + request.m_Target +
                                   "' (reason: " + std::string(Cli::k_ReasonCpuNativeCross) + ")");
    }
    if (const auto k_Error = TargetConfigError(*m_Selected, request.m_Cpu, request.m_TargetFeatureChanges);
        !k_Error.empty())
    {
        return k_Fail("E0005", "--cpu / --target-feature: " + k_Error);
    }
    // H5.3a slice 2: a project plan carries the profile chain and every package's
    // features (schema 2); the single-file flags would contradict it.
    if (!request.m_SourcePlanPath.empty() &&
        (!request.m_Profile.empty() || !request.m_Features.empty() || !request.m_DeclaredFeatures.empty()))
    {
        return k_Fail("E0005", "--profile / --feature / --declare-feature are single-file options; a "
                               "source plan carries the profile and package features");
    }
    BuildConfig config = MakeBuildConfig(*m_Selected, request.m_Profile, request.m_Release, request.m_Features,
                                         request.m_DeclaredFeatures, !request.m_SourcePlanPath.empty(), request.m_Cpu,
                                         request.m_TargetFeatureChanges);
    config.m_TestBuild = request.m_TestBuild;

    return config;
}

auto FilePlan::CheckSanitizers(const FileRequest& request, Source& source) -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    // H1.5 slice 5d (D516): a fuzzer build needs its target; only a fuzzer build
    // takes one.
    m_Fuzzer = request.m_Sanitize.find("fuzzer") != std::string::npos;
    if (m_Fuzzer != !request.m_FuzzTarget.empty())
    {
        return k_Fail("E0005", m_Fuzzer ? "--sanitize=" + request.m_Sanitize + " needs --fuzz-target=FN"
                                        : std::string("--fuzz-target needs --sanitize=fuzzer or "
                                                      "--sanitize=address,fuzzer"));
    }
    m_AddressSanitizer = request.m_Sanitize.find("address") != std::string::npos;
    // R8.2 (D-R8.11): `thread` builds only where buildable_sanitizers lists it
    // (Linux).
    m_ThreadSanitizer = request.m_Sanitize == "thread";
    // Windows links the ASan DLL (D510); Linux links the static runtime (slice
    // 5b, D512).
    if (!request.m_Sanitize.empty())
    {
        const auto k_Buildable = BuildableSanitizers(*m_Selected);
        if (std::find(k_Buildable.begin(), k_Buildable.end(), request.m_Sanitize) == k_Buildable.end())
        {
            return k_Fail("E0816", "--sanitize=" + request.m_Sanitize + " is not available for target '" +
                                       request.m_Target + "' on this compiler");
        }
    }
    const bool k_CheckOrObj = (request.m_Command == "check" && !request.HasEmitKind("dylib")) || request.m_EmitObj;
    const auto k_Mode = NativeTools::ToolchainModeName();
    if (!k_CheckOrObj && NativeTools::IsBundledManifestBroken())
    {
        if (k_Mode == "invalid")
        {
            return k_Fail("E0901",
                          "invalid AGNI_TOOLCHAIN_MODE value (expected 'bundled', 'system', or 'development')");
        }
        return k_Fail("E0901", "bundled portable toolchain manifest toolchain.json is missing or invalid (reason: " +
                                   std::string(Cli::k_ReasonSdkMissing) + "); refusing fallback to system tools");
    }
    // P02-02: pure check / --emit-obj never scans SDKs unless --target-sdk is explicitly supplied.
    const bool k_ShouldSelectSdk = !k_CheckOrObj || !request.m_TargetSdk.empty();
    const Fs::path k_BundledTargets =
        (k_ShouldSelectSdk && k_Mode != "system") ? NativeTools::BundledTargetsRoot() : Fs::path{};
    const auto k_SdkSel = k_ShouldSelectSdk
                              ? Cli::ResolveSdkSelection(*m_Selected, request.m_TargetSdk, {}, k_BundledTargets)
                              : Cli::SdkSelectionInfo{};
    const bool k_IsBundledDefaultTarget =
        (k_Mode == "bundled") && (std::string_view(m_Selected->m_Name) ==
                                  std::string_view(ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name));
    const bool k_HasHostSdkSelection = !request.m_TargetSdk.empty() || k_IsBundledDefaultTarget ||
                                       (k_SdkSel.m_Source == Cli::SdkSource::UserStore) ||
                                       (k_SdkSel.m_Source == Cli::SdkSource::Conventional && k_Mode != "system");
    const bool k_NeedsExternalSdk = !request.m_TargetSdk.empty() ||
                                    (!k_CheckOrObj && (!NativeTargetAvailable(*m_Selected) || k_HasHostSdkSelection));
    if (k_NeedsExternalSdk)
    {
        if (k_SdkSel.m_Source == Cli::SdkSource::None || k_SdkSel.m_Path.empty())
        {
            return k_Fail("E0901", "target SDK for '" + request.m_Target +
                                       "' is invalid (reason: " + std::string(Cli::k_ReasonSdkMissing) + ")");
        }
        const std::optional<RuntimeVariantKind> k_RequiredVariant = [&]() -> std::optional<RuntimeVariantKind>
        {
            if (k_CheckOrObj)
            {
                return std::nullopt;
            }
            const auto k_Variant = ResolveRuntimeVariant(request.m_OptLevel, request.m_TraceResources,
                                                         m_AddressSanitizer, m_ThreadSanitizer);
            if (!k_Variant)
            {
                RecordFailure(source, Diagnostic{"E0901",
                                                 k_Variant.error().m_Message +
                                                     " (reason: " + std::string(k_Variant.error().ReasonCode()) + ")",
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return std::nullopt;
            }
            return *k_Variant;
        }();
        if (!k_CheckOrObj && !k_RequiredVariant)
        {
            return false;
        }
        auto verified = LoadAndVerifyTargetSdk(k_SdkSel.m_Path, *m_Selected, k_RequiredVariant, "1", false);
        if (!verified)
        {
            return k_Fail("E0901",
                          verified.error().m_Message + " (reason: " + std::string(verified.error().ReasonCode()) + ")");
        }
        if (!k_CheckOrObj)
        {
            const std::filesystem::path k_Sysroot = verified->m_Manifest.m_Sysroot.empty()
                                                        ? std::filesystem::path()
                                                        : verified->m_Root / verified->m_Manifest.m_Sysroot;
            if (request.m_Command == "run" && (!CanRunOnHost(*m_Selected) || !request.m_Runner.empty()))
            {
                const auto k_Exec = Cli::ResolveExecutionPlan(*m_Selected, request.m_Runner, k_Sysroot);
                if (!k_Exec.Runnable())
                {
                    return k_Fail("E0901", "cannot run target '" + request.m_Target + "' (reason: " + k_Exec.m_Reason +
                                               "): " + k_Exec.m_Remedy);
                }
            }
            const LinkFlavor k_Flavor = TargetLinkFlavor(*m_Selected);
            m_HasExternalSdk = true;
            m_VerifiedSdk = std::move(*verified);
            if (k_Flavor == LinkFlavor::ElfGnu || k_Flavor == LinkFlavor::CoffGnu)
            {
                CrossLinkSdk crossSdk;
                crossSdk.m_Sysroot = k_Sysroot;
                crossSdk.m_DynamicInterpreter = m_VerifiedSdk->m_Manifest.m_Interpreter;
                for (const auto& libRoot : m_VerifiedSdk->m_Manifest.m_LibraryRoots)
                {
                    crossSdk.m_LibraryRoots.push_back(m_VerifiedSdk->m_Root / libRoot);
                }
                CrossLinkTools crossTools;
                crossTools.m_Clang = NativeTools::Clang();
                crossTools.m_Lld = NativeTools::GnuLinker(k_Flavor == LinkFlavor::CoffGnu);
                crossTools.m_Archiver = NativeTools::GnuArchiver();
                // Strict provider isolation: never fall back to InspectTarget PATH probing in bundled/invalid modes.
                if (k_Mode != "bundled" && k_Mode != "invalid" &&
                    (crossTools.m_Clang.empty() || crossTools.m_Lld.empty() || crossTools.m_Archiver.empty()))
                {
                    const bool k_ClangOverride = NativeTools::IsExplicitEnvSet("AGNI_CLANG");
                    const bool k_LldOverride = NativeTools::IsExplicitEnvSet("AGNI_LLD");
                    const bool k_ArOverride = NativeTools::IsExplicitEnvSet("AGNI_LLVM_AR");
                    if (!k_ClangOverride || !k_LldOverride || !k_ArOverride)
                    {
                        const auto k_Doctor =
                            Cli::InspectTarget(*m_Selected, PathToUtf8(k_SdkSel.m_Path), false, false);
                        for (const auto& tool : k_Doctor.m_Tools)
                        {
                            if (tool.m_Name == "clang" && crossTools.m_Clang.empty() && !k_ClangOverride &&
                                !tool.m_Path.empty())
                            {
                                crossTools.m_Clang = tool.m_Path;
                            }
                            else if (tool.m_Name == "ld.lld" && crossTools.m_Lld.empty() && !k_LldOverride &&
                                     !tool.m_Path.empty())
                            {
                                crossTools.m_Lld = tool.m_Path;
                            }
                            else if (tool.m_Name == "llvm-ar" && crossTools.m_Archiver.empty() && !k_ArOverride &&
                                     !tool.m_Path.empty())
                            {
                                crossTools.m_Archiver = tool.m_Path;
                            }
                        }
                    }
                }
                const bool k_StaticLib = request.m_LibraryKind == "static";
                if (k_StaticLib && crossTools.m_Archiver.empty())
                {
                    if (NativeTools::IsExplicitEnvSet("AGNI_LLVM_AR"))
                    {
                        return k_Fail("E9000", "configured AGNI_LLVM_AR override is invalid or missing for target '" +
                                                   request.m_Target + "'");
                    }
                    return k_Fail("E0901", "missing archiver (llvm-ar) for target '" + request.m_Target +
                                               "' (reason: " + std::string(Cli::k_ReasonToolMissing) + ")");
                }
                if (!k_StaticLib && (crossTools.m_Clang.empty() || crossTools.m_Lld.empty()))
                {
                    if (crossTools.m_Clang.empty() && NativeTools::IsExplicitEnvSet("AGNI_CLANG"))
                    {
                        return k_Fail("E9000", "configured AGNI_CLANG override is invalid or missing for target '" +
                                                   request.m_Target + "'");
                    }
                    if (crossTools.m_Lld.empty() && NativeTools::IsExplicitEnvSet("AGNI_LLD"))
                    {
                        return k_Fail("E9000", "configured AGNI_LLD override is invalid or missing for target '" +
                                                   request.m_Target + "'");
                    }
                    const std::string k_MissingName = crossTools.m_Clang.empty() ? "clang" : "ld.lld";
                    return k_Fail("E0901", "missing " + k_MissingName + " for target '" + request.m_Target +
                                               "' (reason: " + std::string(Cli::k_ReasonToolMissing) + ")");
                }
                m_CrossSdk = std::move(crossSdk);
                m_CrossTools = std::move(crossTools);
            }
        }
    }
    if (request.m_Command == "run" && !request.m_Runner.empty() && !m_HasExternalSdk)
    {
        const auto k_Exec = Cli::ResolveExecutionPlan(*m_Selected, request.m_Runner, {});
        if (!k_Exec.Runnable())
        {
            return k_Fail("E0901", "cannot run with --runner " + request.m_Runner + " (reason: " + k_Exec.m_Reason +
                                       "): " + k_Exec.m_Remedy);
        }
    }
    return true;
}

auto FilePlan::ResolveObjectKeys(const FileRequest& request, Source& source) -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    // The set as it enters keys, slot, link identity and the no-op context
    // (D509): a fuzzer build's shim calls its target, so the target is part of it
    // (D516).
    m_SanitizeKey =
        request.m_FuzzTarget.empty() ? request.m_Sanitize : request.m_Sanitize + " target=" + request.m_FuzzTarget;
    // L3 (D639): a test build lowers the tests and its own entry: keyed apart.
    if (!request.m_TestModulesPath.empty())
    {
        if (!request.m_TestBuild && !request.m_BenchBuild)
        {
            return k_Fail("E0005", "--test-modules needs --test or --bench");
        }
        const auto k_Listed = ReadBounded(request.m_TestModulesPath, MetadataSizeLimit());
        if (k_Listed.m_Status != BoundedRead::Status::Ok || k_Listed.m_Text.size() > MetadataSizeLimit())
        {
            return k_Fail("E0005", "cannot read the --test-modules list");
        }
        std::istringstream lines(k_Listed.m_Text);
        for (std::string line; std::getline(lines, line);)
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (!line.empty())
            {
                m_TestModules.push_back(line);
            }
        }
    }
    if (request.m_TestBuild || request.m_BenchBuild)
    {
        const std::string k_Tag = request.m_BenchBuild ? "bench" : "test";
        m_SanitizeKey += m_SanitizeKey.empty() ? k_Tag : " " + k_Tag;
        if (!m_TestModules.empty())
        {
            // The extra modules change what is built, and a new file is no logged
            // input.
            std::string joined;
            for (const auto& name : m_TestModules)
            {
                joined += name + '\n';
            }
            m_SanitizeKey += ":" + Fingerprint(joined).substr(0, 16);
        }
    }
    // R6a.8 (D988): the libraries shape the link; keyed like the driver
    // (project_main) keys them for its in-process no-op check. None -> keys
    // unchanged.
    if (const auto k_Key = LinkLibrariesKey(request.m_LinkLibraries); !k_Key.empty())
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + k_Key;
    }
    // H5.2: a CPU / feature change shapes every object (CGU keys, slot, no-op).
    // H5.3a slice 2: profiles + package features are not keyed here: each unit's
    // CGU key hashes the evaluations its selection read (condition_inputs), the
    // no-op record the plan / the single-file flags (request.conditions).
    if (const auto k_Key = TargetConfigKey(m_Build); !k_Key.empty())
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + k_Key;
    }
    // RF2.a2: the library kind shapes objects (dllexport) and the link (slot,
    // no-op record, as the driver keys it for its in-process check). Executables
    // keep their keys.
    if (m_Library)
    {
        m_SanitizeKey +=
            (m_SanitizeKey.empty() ? "" : " ") + LibraryKey(request.m_LibraryKind, request.m_HeaderPath.string());
    }
    if (m_HotReload)
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + std::string("hot-reload");
    }
    if (request.m_Coverage)
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + std::string("coverage");
    }
    if (request.m_ErrorTraces)
    {
        m_SanitizeKey += (m_SanitizeKey.empty() ? "" : " ") + std::string("error-traces");
    }
    if (request.m_LanguageMode != LanguageMode::Legacy)
    {
        if (!m_SanitizeKey.empty())
        {
            m_SanitizeKey += ' ';
        }
        m_SanitizeKey += "language=";
        m_SanitizeKey += LanguageModeName(request.m_LanguageMode);
    }
    // H2.4a (D581): the checks shape every CGU's object, so always key the
    // resolved effective setting directly instead of relying on profile defaults.
    m_UnsafeChecks = request.m_UnsafeChecksFlag.value_or(!request.m_Release);
    m_UnsafeChecksKey = m_UnsafeChecks ? "on" : "off";
    return true;
}

auto FilePlan::ResolvePgo(const FileRequest& request, Source& source) -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    if (!request.m_PgoGenerateDir.empty())
    {
        std::error_code ec;
        const Fs::path k_Abs = Fs::absolute(request.m_PgoGenerateDir, ec);
        if (ec)
        {
            return k_Fail("E0005", "cannot resolve --pgo-generate directory '" + request.m_PgoGenerateDir.string() +
                                       "': " + ec.message());
        }
        const Fs::path k_AbsDir = k_Abs.lexically_normal();
        Fs::create_directories(k_AbsDir, ec);
        if (ec)
        {
            return k_Fail("E0005",
                          "cannot create --pgo-generate directory '" + k_AbsDir.string() + "': " + ec.message());
        }
        if (!Fs::is_directory(k_AbsDir, ec) || ec)
        {
            return k_Fail("E0005", "--pgo-generate path must be a directory, not a file");
        }
        m_PgoMode = PgoMode::Generate;
        m_PgoPath = k_AbsDir.string();
        m_PgoKey = "generate:" + k_AbsDir.generic_string();
    }
    else if (!request.m_PgoUsePath.empty())
    {
        std::error_code ec;
        const Fs::path k_Abs = Fs::absolute(request.m_PgoUsePath, ec);
        if (ec)
        {
            return k_Fail("E0005", "cannot resolve --pgo-use profile file '" + request.m_PgoUsePath.string() +
                                       "': " + ec.message());
        }
        const Fs::path k_AbsFile = k_Abs.lexically_normal();
        const auto k_Bytes = TryReadWholeFile(k_AbsFile);
        if (!k_Bytes)
        {
            return k_Fail("E0005",
                          "cannot read --pgo-use profile file '" + k_AbsFile.string() + "': " + k_Bytes.error());
        }
        if (k_Bytes->empty())
        {
            return k_Fail("E0005", "--pgo-use profile file not found or empty: " + k_AbsFile.string());
        }
        const Digest k_Digest = HashBytes(*k_Bytes);
        m_PgoMode = PgoMode::Use;
        m_PgoPath = k_AbsFile.string();
        m_PgoKey = "use:" + ToHex(k_Digest);
    }
    return true;
}

auto FilePlan::SelectRuntime(const FileRequest& request, Source& source) -> bool
{
    // --emit-obj links nothing, so it needs no embedded runtime (any profile,
    // D919).
    if ((request.m_Command != "check" || request.HasEmitKind("dylib")) && !request.m_EmitObj)
    {
        if (m_HasExternalSdk && m_VerifiedSdk)
        {
            const auto& manifest = m_VerifiedSdk->m_Manifest;
            ExternalRuntimeBundle bundle;
            bundle.m_TargetTriple = manifest.m_Triple;
            bundle.m_RuntimeAbi = 1;
            for (const auto& variant : manifest.m_RuntimeVariants)
            {
                bundle.m_Variants.emplace_back(
                    variant.m_Name, RuntimeArtifactRef{m_VerifiedSdk->m_Root / variant.m_Path, variant.m_Sha256, 1});
            }
            bundle.m_Builtins =
                RuntimeArtifactRef{m_VerifiedSdk->m_Root / manifest.m_Builtins.m_Path, manifest.m_Builtins.m_Sha256, 1};
            const RuntimeVariantKey k_Key{m_Optimize, request.m_TraceResources, m_AddressSanitizer, m_ThreadSanitizer};
            const auto k_Resolved = ResolveRuntimeForTarget(m_Selected->m_LlvmTriple, k_Key, &bundle, 1);
            if (!k_Resolved)
            {
                RecordFailure(source, Diagnostic{"E0901",
                                                 "SDK runtime selection failed for '" + request.m_Target +
                                                     "': " + k_Resolved.error().m_Message,
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return false;
            }
            auto rtBytes = TryReadWholeFile(k_Resolved->m_RuntimePath);
            auto biBytes = TryReadWholeFile(k_Resolved->m_BuiltinsPath);
            if (!rtBytes || !biBytes)
            {
                RecordFailure(source, Diagnostic{"E9000",
                                                 "cannot read verified SDK runtime/builtins: " +
                                                     (!rtBytes ? rtBytes.error() : biBytes.error()),
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return false;
            }
            m_OwnedRuntimeBytes = std::move(*rtBytes);
            m_OwnedInt128Bytes = std::move(*biBytes);
            m_RuntimeBytes = m_OwnedRuntimeBytes;
            m_Int128Bytes = m_OwnedInt128Bytes;
            m_ExternalRuntimePath = k_Resolved->m_RuntimePath;
            m_ExternalBuiltinsPath = k_Resolved->m_BuiltinsPath;
            return true;
        }
        m_RuntimeBytes = EmbeddedRuntime(m_Selected->m_LlvmTriple, m_Optimize, request.m_TraceResources,
                                         m_AddressSanitizer, m_ThreadSanitizer);
        m_Int128Bytes = EmbeddedInt128(m_Selected->m_LlvmTriple);
        if (m_RuntimeBytes.empty() || m_Int128Bytes.empty())
        {
            const std::string k_Missing = m_RuntimeBytes.empty() && m_Int128Bytes.empty()
                                              ? "panic runtime or int128 helpers"
                                          : m_RuntimeBytes.empty() ? "panic runtime"
                                                                   : "int128 helpers";
            RecordFailure(source, Diagnostic{"E9000",
                                             "this compiler embeds no " + k_Missing + " for target '" +
                                                 request.m_Target + "'; rebuild the compiler on that host",
                                             {0, 0},
                                             source.Locate({0, 0})});
            return false;
        }
    }
    return true;
}

auto FilePlan::ReadSourcePlan(FileRequest& request, Source& source) -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    // P1c 15: the source plan, the toolchain identity and the cache layout are
    // settled before the frontend: the no-op fast path (D42) needs them, and a
    // hit skips the frontend entirely. Failures that used to be reported after
    // the frontend still are.

    if (!request.m_SourcePlanPath.empty())
    {
        if (!request.m_ModuleRoot.empty())
        {
            return k_Fail("E0005", "--source-plan and --module-root cannot be combined");
        }
        m_SourcePlan = ::Agni::ReadSourcePlan(source, request.m_SourcePlanPath);
        if (!m_SourcePlan || !source.m_Diagnostics.empty())
        {
            return false;
        }
        if (!m_SourcePlan->m_Profiles.empty())
        {
            // The chain base picks the optimization level the driver passes as
            // --release; a plan whose base disagrees with the flag would key and
            // build the wrong mode.
            if ((m_SourcePlan->m_Profiles.back() == "release") != request.m_Release)
            {
                return k_Fail("E0005", request.m_Release ? "--release contradicts the source plan's dev profile chain"
                                                         : "the source plan's release profile chain needs --release");
            }
            m_Build.m_Profiles = m_SourcePlan->m_Profiles;
        }
        for (const auto& [k_Id, k_Package] : m_SourcePlan->m_Packages)
        {
            m_Build.m_Packages.push_back({k_Id, k_Package.m_Features, k_Package.m_DeclaredFeatures});
        }
        std::sort(m_Build.m_Packages.begin(), m_Build.m_Packages.end(),
                  [](const BuildConfig::PackageFeatures& left, const BuildConfig::PackageFeatures& right)
                  {
                      return left.m_Id < right.m_Id;
                  });
    }
    if (request.m_ModuleRoot.empty())
    {
        request.m_ModuleRoot = Fs::path(source.m_Path).parent_path();
    }
    return true;
}
} // namespace Agni
