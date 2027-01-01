#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "driver/link/ToolchainResolver.hpp"
#include "Target.hpp"
#include "target/AndroidTarget.hpp"
#include "target/TargetPlan.hpp"

namespace Agni
{

struct AndroidProviderRequest
{
    const TargetDescription* m_Target = nullptr;
    int m_ApiLevel = k_DefaultAndroidMinApi;
    bool m_ApiExplicit = false;
    std::filesystem::path m_ExplicitNdkPath;
    std::filesystem::path m_ExplicitRuntimeSdkPath;
    std::string m_PinnedRevision = std::string(k_PinnedAndroidNdkRevision);
    bool m_RequireExactRevision = true;
    bool m_RequireRuntimePack = false;
    std::optional<RuntimeVariantKind> m_RequiredRuntimeVariant;
    std::string m_ExpectedRuntimeAbi = "1";
    std::string m_HostOs;
    std::string m_HostArch;
};

struct AndroidProvider
{
    std::filesystem::path m_NdkRoot;
    std::string m_NdkSource; // "cli", "env", "sdk_root"
    std::string m_NdkRevision;
    std::string m_HostTag;
    std::filesystem::path m_ToolchainRoot;
    std::filesystem::path m_Sysroot;
    std::filesystem::path m_Clang;
    std::filesystem::path m_ClangPlusPlus;
    std::filesystem::path m_Lld;
    std::filesystem::path m_Archiver;
    std::filesystem::path m_Readelf;
    std::filesystem::path m_Strip;
    std::filesystem::path m_Nm;
    std::filesystem::path m_ClangResourceDir;
    std::vector<std::filesystem::path> m_IncludeRoots;
    std::vector<std::filesystem::path> m_LibraryRoots;
    int m_ApiLevel = 0;
    std::string m_Abi;
    std::string m_ClangTriple;
    std::string m_NdkStamp;
    std::optional<VerifiedTargetSdk> m_RuntimePack;
    std::string m_RuntimeStamp;
    std::string m_ProviderStamp;
};

struct AndroidCacheStamp
{
    std::string m_NdkRoot;
    std::string m_NdkRevision;
    std::string m_NdkStamp;
    std::string m_RuntimeRoot;
    std::string m_RuntimeStamp;
    std::string m_RuntimeAbi;
    int m_ApiLevel = 0;
    bool m_NdkAvailable = false;
    bool m_RuntimeAvailable = false;
};

// Resolves Android NDK installation separately from optional Agni Android runtime pack (--target-sdk).
// Precedence: --android-ndk -> AGNI_ANDROID_NDK -> <ANDROID_SDK_ROOT|ANDROID_HOME>/ndk/<pinned_rev>.
// Never silently falls back when an explicit CLI/env path is invalid.
[[nodiscard]]
auto ResolveAndroidProvider(const AndroidProviderRequest& request) -> std::expected<AndroidProvider, TargetError>;

// Lightweight cache-invalidation stamp without walking the NDK or sysroot tree.
// Reads only source.properties, meta/abis.json, meta/platforms.json, and runtime target-sdk.json metadata.
[[nodiscard]]
auto ReadAndroidCacheStamp(const TargetDescription& target, int apiLevel,
                           const std::filesystem::path& explicitNdkPath,
                           const std::filesystem::path& explicitRuntimeSdkPath,
                           std::string_view pinnedRevision = k_PinnedAndroidNdkRevision) -> AndroidCacheStamp;

// Resolves the candidate NDK root and provenance ("cli", "env", "sdk_root", or "none") without validating files.
struct AndroidNdkRootSelection
{
    std::filesystem::path m_Root;
    std::string m_Source = "none";
};

[[nodiscard]]
auto SelectAndroidNdkRoot(const std::filesystem::path& explicitNdkPath,
                          std::string_view pinnedRevision = k_PinnedAndroidNdkRevision) -> AndroidNdkRootSelection;

} // namespace Agni
