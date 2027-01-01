#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project
{
struct Graph;

enum class VeylLinkMode
{
    Shared,
    Static
};

struct HostVeylTools
{
    std::filesystem::path m_Root, m_Cli, m_Veneer, m_Version;
    std::string m_PackageVersion;
    std::string m_Schema = "UIX SDK 2";
    std::string m_HostPlatform;
    std::string m_CompilerVersion;
    std::string m_IdentityDigest;
};

struct TargetVeylRuntime
{
    std::filesystem::path m_Root, m_Runtime, m_Version;
    std::string m_PackageVersion;
    std::string m_Schema = "UIX SDK 2";
    std::string m_Target;
    std::string m_Abi;
    std::string m_CompilerVersion;
    std::string m_RhiftVersion;
    std::uint32_t m_MinApi = 0;
    VeylLinkMode m_LinkMode = VeylLinkMode::Shared;
    bool m_SingleGraph = false;
    std::string m_IdentityDigest;
};

struct VeylSdkPair
{
    HostVeylTools m_Host;
    TargetVeylRuntime m_Target;
};

[[nodiscard]]
auto ValidateVeylSdkPair(const HostVeylTools& host, const TargetVeylRuntime& target, const std::string& expectedTarget,
                         std::uint32_t requestedApi) -> std::expected<void, Error>;

[[nodiscard]]
auto ResolveVeylSdkPair(const std::string& target, std::uint32_t requestedApi = 0)
    -> std::expected<VeylSdkPair, Error>;

// One invocation owns a prepared set of runtime artifacts. Check both
// destinations before compilation and repeat checks immediately before writing.
struct ProjectArtifacts
{
    std::filesystem::path m_Runtime, m_Bundle, m_Cache;
    bool m_Cached = false;
    const char* m_Phase = "veyl";
    std::string m_Target;
    std::string m_HostSdkId;
    std::string m_TargetSdkId;
    VeylLinkMode m_LinkMode = VeylLinkMode::Shared;
    bool m_SingleGraph = false;
    std::vector<std::string> m_DepInputs;
    [[nodiscard]]
    auto TryPreflight(const std::filesystem::path& binary, const std::filesystem::path& copyTo) const
        -> std::expected<void, Error>;
    [[nodiscard]]
    auto TryDeploy(const std::filesystem::path& binary, const std::filesystem::path& copyTo,
                   std::vector<std::string>& copied) const -> std::expected<void, Error>;
};
[[nodiscard]]
auto TryPrepareProjectInputs(Graph& graph, bool release, const std::string& target)
    -> std::expected<ProjectArtifacts, Error>;
} // namespace Agni::Project
