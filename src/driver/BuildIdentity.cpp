#include "driver/BuildIdentity.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <system_error>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IdentityRecord.hpp"
#include "link/LinkOptions.hpp"
#include "model/LanguageMode.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

BuildIdentity::BuildIdentity(const FileRequest& fileRequest, const FilePlan& filePlan, Source& source,
                             std::string buildId)
    : m_CompilerIdentity(std::move(buildId))
{
    // Use the same toolchain environment as the project driver (D70 / D71).
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        RecordFailure(source, Diagnostic{"E9000", k_Exe.error(), {0, 0}, source.Locate({0, 0})});
        m_Ok = false;
        return;
    }
    m_Request.m_Toolchain = MakeNoopToolchain(*k_Exe, m_CompilerIdentity);
    const bool k_PureCheck = fileRequest.m_Command == "check" && !fileRequest.HasEmitKind("dylib");
    const bool k_EmitObjFast =
        fileRequest.m_EmitObj && filePlan.m_BackendKey == "fast" && !NativeTools::IsExplicitEnvSet("AGNI_LLVM_LIBRARY");
    m_LlvmMissing = !k_PureCheck && !k_EmitObjFast && m_Request.m_Toolchain.m_LlvmMissing;
    const bool k_CrossStatic = fileRequest.m_LibraryKind == "static";
    const bool k_CrossLinkerMissing =
        filePlan.m_CrossTools.has_value()
            ? (k_CrossStatic ? filePlan.m_CrossTools->m_Archiver.empty()
                             : (filePlan.m_CrossTools->m_Clang.empty() || filePlan.m_CrossTools->m_Lld.empty()))
            : m_Request.m_Toolchain.m_LinkerMissing;
    m_LinkerMissing = !k_PureCheck && !fileRequest.m_EmitObj && k_CrossLinkerMissing;
    if (!k_PureCheck)
    {
        if (!ResolveLinkInputs(fileRequest, filePlan, source))
        {
            m_Ok = false;
            return;
        }
    }
    // D42 / D64: the request's input manifest: per source, explicit output (none
    // = the default output, recorded in the manifest), options. With -o it shares
    // the CGU slot.
    m_Request.m_SourcePath = source.m_Path;
    m_Request.m_ModuleRoot = fileRequest.m_ModuleRoot;
    std::error_code outEc;
    m_Request.m_RequestedOutput = fileRequest.m_Output.empty() ? Fs::path{} : [&]
    {
        const auto k_Abs = Fs::absolute(fileRequest.m_Output, outEc);
        return (outEc ? fileRequest.m_Output : k_Abs).lexically_normal();
    }();
    m_Request.m_CacheRoot = fileRequest.m_CacheRoot;
    m_Request.m_TimingsPath = fileRequest.m_TimingsPath;
    m_Request.m_EmitDepsPath = fileRequest.m_EmitDepsPath;
    m_Request.m_SourcePlanPath = fileRequest.m_SourcePlanPath;
    m_Request.m_SourcePlan = filePlan.m_SourcePlan.get();
    m_Request.m_Target = filePlan.m_Selected;
    m_Request.m_Option = filePlan.m_Option;
    m_Request.m_Trace = fileRequest.m_TraceResources;
    m_Request.m_Debug = filePlan.m_DebugName;
    m_Request.m_Remap = filePlan.m_RemapText;
    m_Request.m_Sanitize = filePlan.m_SanitizeKey;
    m_Request.m_UnsafeChecks = filePlan.m_UnsafeChecksKey;
    if (!filePlan.m_SourcePlan)
    {
        m_Request.m_Conditions = BuildConditionsKey(filePlan.m_Build); // with a plan: in its identity
    }
    m_Request.m_Jobs = fileRequest.m_Jobs;
    m_Request.m_BorrowWorkScale = BorrowWorkScale();
    // H1.3a: debug level + remap are input-manifest context fields
    // (agni-input-3), so debug builds take the no-op too and a level change is a
    // miss.
    // --emit-llvm builds never use the store (D59), nor this; the rest is
    // noop_allowed. R6a-5: the panic gate is no part of the request identity, so
    // a gated build never takes the fast path (a hit would skip the gate the
    // previous, ungated build never ran). RF2.a2: a library build keys its kind
    // (sanitize_key); its side products are checked by kind
    // (library_products_missing).
    m_Request.m_Library = fileRequest.m_LibraryKind;
    m_Request.m_Header = fileRequest.m_HeaderPath.string();
    m_Request.m_LinkArchives = fileRequest.m_LinkArchives;
    m_Request.m_LinkCpp = fileRequest.m_LinkCpp;
    m_Request.m_Lto = filePlan.m_LtoKey;
    m_Request.m_Backend = filePlan.m_BackendKey;
    m_Request.m_DevSharedDeps = filePlan.m_DevSharedDepsActive;
    m_Request.m_SharedDepPackages = fileRequest.m_SharedDepPackages;
    m_Request.m_TestFilter = fileRequest.m_TestFilter;
    m_Request.m_Cpu = fileRequest.m_Cpu;
    m_Request.m_TargetFeatures = fileRequest.m_TargetFeatureChanges;
    m_Request.m_RelocationModel = "pic";
    m_Request.m_CodeModel = "default";
    m_Request.m_Pic = true;
    m_Request.m_RuntimeAbi = filePlan.m_VerifiedSdk && !filePlan.m_VerifiedSdk->m_Manifest.m_RuntimeAbi.empty()
                                 ? filePlan.m_VerifiedSdk->m_Manifest.m_RuntimeAbi
                                 : std::string("1");
    m_Request.m_RuntimeVariant =
        ResolveRuntimeVariantKey(filePlan.m_Option, fileRequest.m_TraceResources, filePlan.m_SanitizeKey);
    m_Request.m_SdkRoot = filePlan.m_VerifiedSdk ? filePlan.m_VerifiedSdk->m_Root.string() : fileRequest.m_TargetSdk;
    m_Request.m_LinkFlags = fileRequest.m_LinkLibraries;
}

auto BuildIdentity::ResolveLinkInputs(const FileRequest& fileRequest, const FilePlan& filePlan, Source& source) -> bool
{
    // P08: isolate CGU, link, and no-op manifest cache keys when any safe-opt
    // kill switch is explicitly set; unset leaves keys unchanged.
    for (const char* name : {"AGNI_INTERNAL_OPT_BOUNDS", "AGNI_INTERNAL_OPT_AGGREGATE", "AGNI_INTERNAL_OPT_INDUCTION",
                             "AGNI_INTERNAL_OPT_RANGE_PROOF", "AGNI_INTERNAL_OPT_ATTRS", "AGNI_INTERNAL_OPT_ASYNC",
                             "AGNI_INTERNAL_COST_MODEL"})
    {
        if (const auto k_ValueEnv = TryEnvironmentValue(name); k_ValueEnv && *k_ValueEnv && !(*k_ValueEnv)->empty())
        {
            m_Request.m_Toolchain.m_Llvm += std::string("\n") + name + "=" + **k_ValueEnv;
        }
    }
    if (!filePlan.m_PgoKey.empty())
    {
        m_Request.m_Toolchain.m_Llvm += "\npgo=" + filePlan.m_PgoKey;
    }
    const auto k_Mode = NativeTools::ToolchainModeName();
    const bool k_LlvmCustom = NativeTools::IsExplicitEnvSet("AGNI_LLVM_LIBRARY");
    const bool k_ClangCustom = NativeTools::IsExplicitEnvSet("AGNI_CLANG");
    const bool k_LldCustom = NativeTools::IsExplicitEnvSet("AGNI_LLD");
    m_Request.m_Toolchain.m_Llvm += "\ntoolchain_mode=" + std::string(k_Mode) +
                                    "\nllvm_provider=" + (k_LlvmCustom ? std::string("custom") : std::string(k_Mode));
    // D41: the code generator's identity keys every CGU object; the link-side
    // toolchain below (environment, linker, runtime, SDK, link flags) keys only
    // the executable record so linker-only changes never invalidate pure Agni CGUs.
    m_LlvmIdentity = m_Request.m_Toolchain.m_Llvm;
    std::string toolchain;
    AppendTaggedKeyField(toolchain, "llvm", m_LlvmIdentity);
    AppendTaggedKeyField(toolchain, "compiler", m_CompilerIdentity);
    AppendTaggedKeyField(toolchain, "environment", m_Request.m_Toolchain.m_Environment);
    AppendTaggedKeyField(toolchain, "toolchain_mode", k_Mode);
    AppendTaggedKeyField(toolchain, "llvm_provider", k_LlvmCustom ? "custom" : k_Mode);
    AppendTaggedKeyField(toolchain, "clang_provider", k_ClangCustom ? "custom" : k_Mode);
    AppendTaggedKeyField(toolchain, "lld_provider", k_LldCustom ? "custom" : k_Mode);
    if (!m_LinkerMissing)
    {
        AppendTaggedKeyField(toolchain, "linker", m_Request.m_Toolchain.m_Linker);
    }
    m_RuntimeFp = Fingerprint(filePlan.m_RuntimeBytes);
    m_Int128Fp = Fingerprint(filePlan.m_Int128Bytes);
    const std::string k_RuntimeVariant =
        ResolveRuntimeVariantKey(filePlan.m_Option, fileRequest.m_TraceResources, filePlan.m_SanitizeKey);
    const std::string k_SdkPath =
        filePlan.m_VerifiedSdk ? filePlan.m_VerifiedSdk->m_Root.string() : fileRequest.m_TargetSdk;
    const TargetSdkCacheStamp k_SdkStamp =
        filePlan.m_Selected ? ReadTargetSdkCacheStamp(*filePlan.m_Selected, k_SdkPath, nullptr) : TargetSdkCacheStamp{};
    const std::string k_SdkGeneration =
        filePlan.m_VerifiedSdk ? filePlan.m_VerifiedSdk->m_ProvenanceStamp : k_SdkStamp.m_Generation;
    const std::string k_RuntimeAbi =
        filePlan.m_VerifiedSdk && !filePlan.m_VerifiedSdk->m_Manifest.m_RuntimeAbi.empty()
            ? filePlan.m_VerifiedSdk->m_Manifest.m_RuntimeAbi
            : (k_SdkStamp.m_Available && !k_SdkStamp.m_RuntimeAbi.empty() ? k_SdkStamp.m_RuntimeAbi : std::string("1"));
    std::string runtimeContext = "agni-runtime-9\n";
    AppendTaggedKeyField(runtimeContext, "runtime_abi", k_RuntimeAbi);
    AppendTaggedKeyField(runtimeContext, "runtime_variant", k_RuntimeVariant);
    AppendTaggedKeyField(runtimeContext, "runtime_fp", m_RuntimeFp);
    AppendTaggedKeyField(runtimeContext, "builtins_fp", m_Int128Fp);
    const auto [k_EffectiveCpu, k_EffectiveFeatures] =
        filePlan.m_Selected ? ResolveEffectiveCpuAndFeatures(*filePlan.m_Selected, fileRequest.m_Cpu,
                                                             fileRequest.m_TargetFeatureChanges, filePlan.m_SanitizeKey)
                            : std::pair<std::string, std::string>{};
    const std::string_view k_DataLayout = (filePlan.m_Selected && filePlan.m_Selected->m_LlvmDatalayout)
                                              ? std::string_view(filePlan.m_Selected->m_LlvmDatalayout)
                                              : std::string_view{};
    // agni-link-8: canonical length-delimited tagged link identity.
    // Includes triple, data layout, ABI/environment, effective CPU & feature closure, backend, reloc,
    // code model, PIC, toolchain mode/provider, runtime ABI/variant/bytes, SDK generation & used-file stamp,
    // ordered link flags/archives, and excludes runner & runner environment strictly.
    m_LinkIdentity = "agni-link-8\n";
    AppendTaggedKeyField(m_LinkIdentity, "identity_version", BuildIdentityRecordTag());
    AppendTaggedKeyField(m_LinkIdentity, "toolchain", toolchain);
    AppendTaggedKeyField(m_LinkIdentity, "triple",
                         filePlan.m_Triple ? std::string_view(filePlan.m_Triple) : std::string_view{});
    AppendTaggedKeyField(m_LinkIdentity, "target_abi",
                         (filePlan.m_Selected && filePlan.m_Selected->m_Abi)
                             ? std::string_view(filePlan.m_Selected->m_Abi)
                             : std::string_view{});
    AppendTaggedKeyField(m_LinkIdentity, "target_env",
                         (filePlan.m_Selected && filePlan.m_Selected->m_Environment)
                             ? std::string_view(filePlan.m_Selected->m_Environment)
                             : std::string_view{});
    AppendTaggedKeyField(m_LinkIdentity, "data_layout", k_DataLayout);
    AppendTaggedKeyField(m_LinkIdentity, "cpu_effective", k_EffectiveCpu);
    AppendTaggedKeyField(m_LinkIdentity, "features_effective", k_EffectiveFeatures);
    AppendTaggedKeyField(m_LinkIdentity, "option", filePlan.m_Option);
    AppendTaggedKeyField(m_LinkIdentity, "runtime", runtimeContext);
    AppendTaggedKeyField(m_LinkIdentity, "debug", filePlan.m_DebugName);
    AppendTaggedKeyField(m_LinkIdentity, "remap", filePlan.m_RemapText);
    AppendTaggedKeyField(m_LinkIdentity, "backend", filePlan.m_BackendKey);
    AppendTaggedKeyField(m_LinkIdentity, "reloc", "pic");
    AppendTaggedKeyField(m_LinkIdentity, "code_model", "default");
    AppendTaggedKeyField(m_LinkIdentity, "pic", "1");
    if (!k_SdkStamp.m_SdkRoot.empty() || !k_SdkGeneration.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "sdk_root",
                             !k_SdkPath.empty() ? std::string_view(k_SdkPath) : std::string_view(k_SdkStamp.m_SdkRoot));
        AppendTaggedKeyField(m_LinkIdentity, "sdk_generation", k_SdkGeneration);
        AppendTaggedKeyField(m_LinkIdentity, "sdk_used_stamp", k_SdkStamp.m_UsedFilesStamp);
    }
    if (const auto k_StdBundle = TryEnvironmentValue("AGNI_INTERNAL_STD_BUNDLE");
        k_StdBundle && *k_StdBundle == std::optional<std::string>("off"))
    {
        AppendTaggedKeyField(m_LinkIdentity, "std_bundle", "off");
    }
    if (filePlan.m_Library)
    {
        AppendTaggedKeyField(m_LinkIdentity, "library", fileRequest.m_LibraryKind);
    }
    // D-C37: the test-only vendored metadata / root overrides change what is linked.
    for (const char* name : {"AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT"})
    {
        if (const auto k_ValueEnv = TryEnvironmentValue(name); k_ValueEnv && *k_ValueEnv && !(*k_ValueEnv)->empty())
        {
            AppendTaggedKeyField(m_LinkIdentity, name, **k_ValueEnv);
        }
    }
    if (!fileRequest.m_Sanitize.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "sanitize", filePlan.m_SanitizeKey);
        AppendTaggedKeyField(m_LinkIdentity, "asan_dll", AsanRuntimeDll().string());
    }
    if (!fileRequest.m_LinkLibraries.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "link_libs", LinkLibrariesKey(fileRequest.m_LinkLibraries));
    }
    for (const auto& archive : fileRequest.m_LinkArchives)
    {
        std::error_code ec;
        const auto k_Abs = Fs::weakly_canonical(Fs::path(archive), ec);
        if (ec || !Fs::is_regular_file(k_Abs, ec))
        {
            RecordFailure(
                source, Diagnostic{"E9002", "missing --link-archive file: " + archive, {0, 0}, source.Locate({0, 0})});
            return false;
        }
        const auto k_Fp = TryFileFingerprint(k_Abs);
        if (!k_Fp)
        {
            RecordFailure(source, Diagnostic{"E9002",
                                             "cannot fingerprint --link-archive file: " + archive + ": " + k_Fp.error(),
                                             {0, 0},
                                             source.Locate({0, 0})});
            return false;
        }
        AppendTaggedKeyField(m_LinkIdentity, "archive", archive + ":" + *k_Fp);
    }
    if (fileRequest.m_LinkCpp)
    {
        AppendTaggedKeyField(m_LinkIdentity, "cpp", "1");
    }
    if (!filePlan.m_LtoKey.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "lto", filePlan.m_LtoKey);
    }
    if (filePlan.m_DevSharedDepsActive)
    {
        AppendTaggedKeyField(m_LinkIdentity, "dev_shared_deps", "1");
        for (const auto& pkg : fileRequest.m_SharedDepPackages)
        {
            AppendTaggedKeyField(m_LinkIdentity, "shared_dep_pkg", pkg);
        }
    }
    if (!fileRequest.m_TestFilter.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "test_filter", fileRequest.m_TestFilter);
    }
    if (fileRequest.m_LanguageMode != LanguageMode::Legacy)
    {
        AppendTaggedKeyField(m_LinkIdentity, "language", LanguageModeName(fileRequest.m_LanguageMode));
    }
    if (!filePlan.m_PgoKey.empty())
    {
        AppendTaggedKeyField(m_LinkIdentity, "pgo", filePlan.m_PgoKey);
    }
    return true;
}
} // namespace Agni
