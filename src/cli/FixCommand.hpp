#pragma once

#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "target.hpp"

namespace Agni
{
struct TargetDescription;
struct ProcessOutput;
} // namespace Agni

namespace Agni::Cli
{
struct ProjectBuildOptions;
struct ProjectFixOptions;
struct ProjectReport;

// All references borrow the project driver's state for this command. No files
// are replaced until the entire edit set has passed validation.
struct FixRequest
{
    const std::filesystem::path& m_Root;
    const Project::Graph& m_Graph;
    const Project::FeatureSets& m_FeatureSets;
    const std::vector<std::string>& m_ProfileChain;
    const std::filesystem::path& m_CustomCacheRoot;
    bool m_CustomCache;
    const TargetDescription& m_Selected;
    const ProjectBuildOptions& m_Build;
    const std::string& m_Cpu;
    const std::vector<std::string>& m_TargetFeatures;
    const std::string& m_PriorityFlag;
    const std::vector<std::pair<std::string, std::string>>& m_DiagEnvironment;

    [[nodiscard]]
    auto RunMigration(const ProjectFixOptions& options, ProjectReport& report) const
        -> std::expected<int, Project::Error>;
    [[nodiscard]]
    auto RunFix(bool dryRun, const std::set<std::string>& codeFilters, bool includeTests,
                const std::vector<Project::Graph>& testGraphs, const Project::FeatureSets& testFeatureSets,
                ProjectReport& report) const -> std::expected<int, Project::Error>;

private:
    [[nodiscard]]
    auto Check(const Project::Graph& inputs, const Project::FeatureSets& features, const char* diagnosticsVersion,
               bool unitTests = false) const -> std::expected<ProcessOutput, Project::Error>;
};
} // namespace Agni::Cli
