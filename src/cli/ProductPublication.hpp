#pragma once

#include <expected>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project
{
struct Graph;
struct ProjectArtifacts;
} // namespace Agni::Project

namespace Agni::Cli
{
struct RuntimeSidecar
{
    const std::filesystem::path& m_Source;
    const std::filesystem::path& m_CacheRoot;
    int m_Opt;
    const std::string& m_SanitizeKey;
    const std::string& m_EffectiveLto;
    bool m_EffectiveDevSharedDeps;
};

struct ProductPublication
{
    const Project::Graph& m_Graph;
    const std::filesystem::path& m_Root;
    std::filesystem::path m_CopyTo;
    const Project::ProjectArtifacts* m_Integration;
    bool m_Verbose;
    std::mutex& m_VerboseMu;

    [[nodiscard]]
    auto GuardMetadata(const std::filesystem::path& written, const char* what) const
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto Preflight(const std::filesystem::path& destination) const -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto Publish(const std::filesystem::path& destination, const std::string& header, const RuntimeSidecar& runtime,
                 std::vector<std::string>& copied) const -> std::expected<void, Project::Error>;
};
} // namespace Agni::Cli
