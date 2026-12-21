#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project
{
struct Graph;
// One invocation owns a prepared set of runtime artifacts. Check both
// destinations before compilation and repeat checks immediately before writing.
struct ProjectArtifacts
{
    std::filesystem::path m_Runtime, m_Bundle, m_Cache;
    bool m_Cached = false;
    const char* m_Phase = "veyl";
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
