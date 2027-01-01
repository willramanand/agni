#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Cli
{
[[nodiscard]]
auto TryCollectTestPrograms(const std::filesystem::path& root)
    -> std::expected<std::vector<std::filesystem::path>, Project::Error>;
auto CollectTestPrograms(const std::filesystem::path& root) -> std::vector<std::filesystem::path>;

// Single-program and bundled test packages share the same import alias
// and feature inheritance in test, check, lint and fix.
class TestPackage
{
public:
    explicit TestPackage(const Project::Graph& base);
    [[nodiscard]]
    auto Alias() const -> const std::string&
    {
        return m_Alias;
    }
    [[nodiscard]]
    auto HasAlias() const -> bool
    {
        return m_ValidAlias;
    }
    [[nodiscard]]
    auto IsAliasShadowedByDependency() const -> bool
    {
        return m_ShadowedByDependency;
    }

    void AddFeatures(Project::FeatureSets& features) const;
    [[nodiscard]]
    auto GraphFor(const std::filesystem::path& entry, const std::filesystem::path& bundleDirectory = {}) const
        -> Project::Graph;

private:
    const Project::Graph& m_Base;
    std::string m_Alias;
    bool m_ValidAlias;
    bool m_ShadowedByDependency = false;
};
} // namespace Agni::Cli
