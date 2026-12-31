#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "backend/llvm/Emit.hpp"
#include "driver/link/ToolchainResolver.hpp"
#include "link/CrossLinkPlan.hpp"
#include "source/PackagePlan.hpp"
#include "Target.hpp"

namespace Agni
{
struct FileRequest;
struct Source;

// Validated configuration and object identity inputs for one invocation.
// The target and embedded byte views have static storage. The plan owns the
// package graph used by cache probes and all frontend phases.
struct FilePlan
{
    // Normalize defaults in the request before any fast path. Native CPU
    // detection stays after the no-op probe so a hit never loads LLVM.
    FilePlan(FileRequest& request, Source& source);
    void ResolveNativeCpu();

    bool m_Library;
    bool m_HotReload = false;
    bool m_Ok = true;
    bool m_Optimize = false;
    bool m_ThinLto = false;
    bool m_DevSharedDepsActive = false;
    bool m_Fuzzer = false;
    bool m_AddressSanitizer = false;
    bool m_ThreadSanitizer = false;
    bool m_UnsafeChecks = false;
    const TargetDescription* m_Selected;
    std::string m_LtoKey;
    BuildConfig m_Build;
    std::string m_SanitizeKey;
    std::vector<std::string> m_TestModules;
    std::string m_UnsafeChecksKey;
    std::string_view m_RuntimeBytes;
    std::string_view m_Int128Bytes;
    std::string m_OwnedRuntimeBytes;
    std::string m_OwnedInt128Bytes;
    std::filesystem::path m_ExternalRuntimePath;
    std::filesystem::path m_ExternalBuiltinsPath;
    bool m_HasExternalSdk = false;
    std::optional<VerifiedTargetSdk> m_VerifiedSdk;
    std::optional<CrossLinkSdk> m_CrossSdk;
    std::optional<CrossLinkTools> m_CrossTools;
    const char* m_Triple = nullptr;
    std::unique_ptr<SourcePlan> m_SourcePlan;
    std::string m_Option;
    std::string m_DebugName;
    std::string m_BackendKey;
    std::string m_RemapText;
    PgoMode m_PgoMode = PgoMode::Off;
    std::string m_PgoPath;
    std::string m_PgoKey;

private:
    auto ConfigureTarget(FileRequest& request, Source& source) -> BuildConfig;
    auto CheckSanitizers(const FileRequest& request, Source& source) -> bool;
    auto ResolveObjectKeys(const FileRequest& request, Source& source) -> bool;
    auto ResolvePgo(const FileRequest& request, Source& source) -> bool;
    auto SelectRuntime(const FileRequest& request, Source& source) -> bool;
    auto ReadSourcePlan(FileRequest& request, Source& source) -> bool;
};

} // namespace Agni
