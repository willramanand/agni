#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include "package/Error.hpp"

namespace Agni::Project
{

struct UpgradeOptions
{
    bool m_CheckOnly = false;
    bool m_Force = false;
    bool m_Quiet = false;
    bool m_Verbose = false;
    bool m_Json = false;
    std::string m_Version;        // optional target version (e.g. "0.5.0" or "v0.5.0")
    std::string m_Repo;           // default "willramanand/agni"
    std::string m_ApiUrl;         // optional override (--api-url or AGNI_UPGRADE_API_URL)
    std::string m_StageDir;       // optional explicit side-by-side sibling dir for portable installs
    std::string m_ExpectedSha256; // optional externally verified archive SHA-256 receipt
};

struct UpgradeResult
{
    std::string m_CurrentVersion;
    std::string m_TargetVersion;
    std::string m_TagName;
    std::string m_Repo;
    std::string m_AssetName;
    std::string m_InstallRoot;
    bool m_CheckOnly = false;
    bool m_UpdateAvailable = false;
    bool m_Upgraded = false;
    bool m_Forced = false;
    bool m_IsPortable = false;
    std::string m_StagedExecutable;
    std::string m_ActivationInstructions;
};

// Distribution flavor and asset namespace helpers (V17).
[[nodiscard]]
auto PortableHostAssetName(std::string_view version) -> std::string;
[[nodiscard]]
auto PortableSdkAssetName(std::string_view version, std::string_view profile, int runtimeAbi = 1) -> std::string;
[[nodiscard]]
auto IsPortableAssetName(std::string_view assetName) -> bool;
[[nodiscard]]
auto IsLegacyAssetName(std::string_view assetName) -> bool;
[[nodiscard]]
auto IsPortableInstallRoot(const std::filesystem::path& installRoot) -> std::expected<bool, Error>;

// Executes agni upgrade. Returns Error on invalid input or failure.
[[nodiscard]]
auto RunUpgrade(const UpgradeOptions& options) -> std::expected<UpgradeResult, Error>;

} // namespace Agni::Project
