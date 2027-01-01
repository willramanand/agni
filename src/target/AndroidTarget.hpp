#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"
#include "target/TargetPlan.hpp"
#include "target/TargetSdkManifest.hpp"

namespace Agni
{

inline constexpr int k_DefaultAndroidMinApi = 28;
inline constexpr int k_AndroidRuntimeMinApi = 28;
inline constexpr int k_AndroidNdkMaxApi = 37;
inline constexpr uint64_t k_AndroidPageSizeBytes = 16384U;
inline constexpr std::string_view k_PinnedAndroidNdkRevision = "30.0.16248370";

enum class AndroidApiOrigin : uint8_t
{
    Default,
    Manifest,
    Cli,
    Env,
    Gradle,
    RuntimePack
};

[[nodiscard]]
auto AndroidApiOriginName(AndroidApiOrigin origin) noexcept -> std::string_view;

struct AndroidApiConstraint
{
    int m_ApiLevel = 0;
    AndroidApiOrigin m_Origin = AndroidApiOrigin::Default;
    std::string m_Source;
};

struct ResolvedAndroidApi
{
    int m_ApiLevel = k_DefaultAndroidMinApi;
    AndroidApiOrigin m_Origin = AndroidApiOrigin::Default;
    bool m_IsExplicit = false;
    std::string m_Source;
};

struct AndroidNdkSourceProperties
{
    std::string m_PkgDesc;
    std::string m_PkgRevision;
    std::string m_PkgBaseRevision;
    std::string m_PkgReleaseName;
};

struct AndroidNdkAbiInfo
{
    std::string m_Abi;
    std::string m_Triple;
    std::string m_LlvmTriple;
    std::string m_Arch;
    int m_Bitness = 0;
    bool m_Default = false;
    bool m_Deprecated = false;
};

struct AndroidNdkPlatformsInfo
{
    int m_MinApi = 0;
    int m_MaxApi = 0;
};

[[nodiscard]]
auto IsAndroidTarget(const TargetDescription& target) noexcept -> bool;

[[nodiscard]]
auto IsAndroidTriple(std::string_view triple) noexcept -> bool;

[[nodiscard]]
auto AndroidAbiName(const TargetDescription& target) noexcept -> std::string_view;

[[nodiscard]]
auto AndroidProfileFromAbi(std::string_view abi) noexcept -> std::string_view;

[[nodiscard]]
auto AndroidElfMachine(const TargetDescription& target) noexcept -> uint16_t;

[[nodiscard]]
auto AndroidTargetFeatures(const TargetDescription& target) noexcept -> std::string_view;

[[nodiscard]]
auto AndroidHostTag(std::string_view hostOs, std::string_view hostArch) noexcept -> std::string_view;

[[nodiscard]]
auto AndroidClangTriple(const TargetDescription& target, int apiLevel) -> std::expected<std::string, TargetError>;

[[nodiscard]]
auto ParseAndroidApiLevel(std::string_view text) -> std::expected<int, TargetError>;

[[nodiscard]]
auto ResolveAndroidApiLevel(std::span<const AndroidApiConstraint> constraints, bool requireExplicit)
    -> std::expected<ResolvedAndroidApi, TargetError>;

[[nodiscard]]
auto ValidateAndroidOperation(const TargetDescription& target, BuildOperation operation, ArtifactKind artifactKind,
                              bool hasLto, bool hasPgo, std::string_view sanitize, std::string_view runner,
                              std::string_view cpu) -> std::expected<void, TargetError>;

[[nodiscard]]
auto ParseNdkSourceProperties(std::string_view text) -> std::expected<AndroidNdkSourceProperties, TargetError>;

[[nodiscard]]
auto ParseNdkAbisJson(std::string_view jsonText) -> std::expected<std::vector<AndroidNdkAbiInfo>, TargetError>;

[[nodiscard]]
auto ParseNdkPlatformsJson(std::string_view jsonText) -> std::expected<AndroidNdkPlatformsInfo, TargetError>;

[[nodiscard]]
auto ValidateAndroidNdkMetadata(const TargetDescription& target, int apiLevel,
                                const AndroidNdkSourceProperties& sourceProperties,
                                std::span<const AndroidNdkAbiInfo> abis, const AndroidNdkPlatformsInfo& platforms,
                                std::string_view pinnedRevision = k_PinnedAndroidNdkRevision,
                                bool requireExactRevision = true) -> std::expected<void, TargetError>;

[[nodiscard]]
auto ValidateAndroidRuntimePackCompatibility(const TargetSdkManifest& manifest, const TargetDescription& target,
                                             int effectiveApiLevel, std::string_view expectedRuntimeAbi = "1")
    -> std::expected<void, TargetError>;

// Parses A2's deterministic `runtime-pack.json` (schema 1) into a normalized TargetSdkManifest.
[[nodiscard]]
auto ParseAndroidRuntimePackManifest(std::string_view jsonText) -> std::expected<TargetSdkManifest, TargetError>;

} // namespace Agni
