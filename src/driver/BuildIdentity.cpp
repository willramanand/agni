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
#include "link/LinkOptions.hpp"
#include "model/LanguageMode.hpp"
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
    m_LlvmMissing = fileRequest.m_Command != "check" && m_Request.m_Toolchain.m_LlvmMissing;
    m_LinkerMissing = fileRequest.m_Command != "check" && m_Request.m_Toolchain.m_LinkerMissing;
    if (fileRequest.m_Command != "check")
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
    // D41: the code generator's identity keys every CGU object; the link-side
    // toolchain below (environment, linker, runtime) only the executable record.
    m_LlvmIdentity = m_Request.m_Toolchain.m_Llvm;
    std::string toolchain = m_LlvmIdentity + "\n" + m_CompilerIdentity;
    toolchain += "\nenvironment=" + m_Request.m_Toolchain.m_Environment;
    if (!m_LinkerMissing)
    {
        toolchain += "\nlinker=" + m_Request.m_Toolchain.m_Linker;
    }
    // The panic runtime is precompiled into this compiler (runtime_embed.hpp);
    // its bytes are keyed by content, so no runtime cache slot exists
    // (agni-runtime-3 slots are ignored). agni-runtime-5 (H1.7): the H1.5 variant
    // set (ASan runtimes) + the H1.6 trace printer. agni-runtime-6 (R1d step 2,
    // D531): + the int128 helper archive. agni-runtime-7 (H7.2): that archive
    // (builtins.a) gains the f16 / bf16 helpers. agni-runtime-8 (H7.7, D920): +
    // the agni_math_* functions (vendored LLVM libc).
    m_RuntimeFp = Fingerprint(filePlan.m_RuntimeBytes);
    m_Int128Fp = Fingerprint(filePlan.m_Int128Bytes);
    const std::string k_RuntimeContext = "agni-runtime-8\n" + m_RuntimeFp + "\n" + m_Int128Fp;
    // What the executable is linked with besides the CGU objects (D40 executable
    // record). H1.1 (D76): the debug level shapes the link (Windows /DEBUG +
    // PDB). agni-link-3: H1.6b /PDBSOURCEPATH (D523) changes the PDB. agni-link-4
    // (VG G3a/G3b): + [c-source] archives and C++ runtime flag. agni-link-6
    // (Phase 4B): fast dev link tuning (O0 NOICF, Windows lldignoreenv +
    // winsysroot, and pre-archived stdlib bundles).
    // agni-link-7 (Phase 5A): fast_x64 vs LLVM backend isolation.
    m_LinkIdentity = "agni-link-7\n" + toolchain + "\n" + filePlan.m_Triple + "\n" + filePlan.m_Option + "\n" +
                     k_RuntimeContext + "\ndebug=" + filePlan.m_DebugName + "\nbackend=" + filePlan.m_BackendKey;
    if (const auto k_StdBundle = TryEnvironmentValue("AGNI_INTERNAL_STD_BUNDLE");
        k_StdBundle && *k_StdBundle == std::optional<std::string>("off"))
    {
        m_LinkIdentity += "\nstd_bundle=off";
    }
    if (filePlan.m_Library)
    {
        m_LinkIdentity += "\nlibrary=" + fileRequest.m_LibraryKind; // RF2.a1: another link line
    }
    // D-C37: the test-only vendored metadata / root overrides change what is
    // linked.
    for (const char* name : {"AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT"})
    {
        if (const auto k_ValueEnv = TryEnvironmentValue(name); k_ValueEnv && *k_ValueEnv && !(*k_ValueEnv)->empty())
        {
            m_LinkIdentity += std::string("\n") + name + "=" + **k_ValueEnv;
        }
    }
    if (!fileRequest.m_Sanitize.empty())
    {
        // H1.5 (D509): the ASan link arguments + runtime DLL shape the executable.
        m_LinkIdentity += "\nsanitize=" + filePlan.m_SanitizeKey + "\n" + AsanRuntimeDll().string();
    }
    if (!fileRequest.m_LinkLibraries.empty())
    {
        m_LinkIdentity += "\n" + LinkLibrariesKey(fileRequest.m_LinkLibraries); // R6a.8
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
        m_LinkIdentity += "\narchive=" + archive + ":" + *k_Fp;
    }
    if (fileRequest.m_LinkCpp)
    {
        m_LinkIdentity += "\ncpp=1";
    }
    if (!filePlan.m_LtoKey.empty())
    {
        m_LinkIdentity += "\nlto=" + filePlan.m_LtoKey;
    }
    if (filePlan.m_DevSharedDepsActive)
    {
        m_LinkIdentity += "\ndev_shared_deps=1";
        for (const auto& pkg : fileRequest.m_SharedDepPackages)
        {
            m_LinkIdentity += "\nshared_dep_pkg=" + pkg;
        }
    }
    if (!fileRequest.m_TestFilter.empty())
    {
        m_LinkIdentity += "\ntest_filter=" + fileRequest.m_TestFilter;
    }
    if (fileRequest.m_LanguageMode != LanguageMode::Legacy)
    {
        m_LinkIdentity += "\nlanguage=";
        m_LinkIdentity += LanguageModeName(fileRequest.m_LanguageMode);
    }
    if (!filePlan.m_PgoKey.empty())
    {
        m_LinkIdentity += "\npgo=" + filePlan.m_PgoKey;
    }
    return true;
}
} // namespace Agni
