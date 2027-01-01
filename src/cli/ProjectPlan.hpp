#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "CSource.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"

namespace Agni::Cli
{
struct ProjectOptions;
struct ProjectReport;

enum class ProjectAction
{
    Complete,
    Compile
};

// The report owns the graph, including any attached imports. This plan owns
// the resolved paths, features and native inputs borrowed by every worker.
// Fetch, plan and vendor commands finish during preparation.
struct ProjectPlan
{
    ProjectPlan() = default;
    [[nodiscard]]
    static auto Create(ProjectOptions& options, ProjectReport& report, const std::filesystem::path& customCacheRoot,
                       bool checkOrLint) -> std::expected<ProjectPlan, Project::Error>;

    ProjectAction m_Action = ProjectAction::Complete;
    std::filesystem::path m_Root;
    std::vector<std::string> m_ProfileChain;
    Project::FeatureSets m_FeatureSets;
    std::filesystem::path m_EffectiveBuildRoot, m_EffectiveCopyTo, m_Compiler;
    Project::CSourceBuildResult m_CsBuild;
    std::vector<std::string> m_InteropLibraries;
    std::vector<std::filesystem::path> m_InteropLibraryDirs;
    std::vector<std::filesystem::path> m_InteropArchives;
    std::optional<Project::ProjectArtifacts> m_Integration;
    bool m_StrictBuild = false;
    bool m_LibraryBuild = false;
    Project::LinkInputs m_ProjectLinks;

private:
    [[nodiscard]]
    auto Resolve(ProjectOptions& options, ProjectReport& report, bool prepare, const std::filesystem::path& logicalRoot)
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto PrepareSources(const ProjectOptions& options, const ProjectReport& report,
                        const std::filesystem::path& customCacheRoot, bool prepare)
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto PrepareBindings(const ProjectOptions& options, ProjectReport& report, bool prepare, bool checkOrLint)
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto PrepareCompilation(const ProjectOptions& options, ProjectReport& report)
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto ResolveLinks(const ProjectReport& report, const std::filesystem::path& customCacheRoot)
        -> std::expected<void, Project::Error>;
};
} // namespace Agni::Cli
