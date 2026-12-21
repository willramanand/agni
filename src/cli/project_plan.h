#ifndef AGNI_SRC_CLI_PROJECT_PLAN_H_
#define AGNI_SRC_CLI_PROJECT_PLAN_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "c_source.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"

namespace Agni::cli {
struct ProjectOptions;
struct ProjectReport;

enum class ProjectAction { kComplete, kCompile };

// The report owns the graph, including any attached imports. This plan owns
// the resolved paths, features and native inputs borrowed by every worker.
// Fetch, plan and vendor commands finish during preparation.
struct ProjectPlan {
  ProjectPlan() = default;
  [[nodiscard]] static std::expected<ProjectPlan, project::Error> Create(
      ProjectOptions& options, ProjectReport& report,
      const std::filesystem::path& custom_cache_root, bool check_or_lint);

  ProjectAction action = ProjectAction::kComplete;
  std::filesystem::path root;
  std::vector<std::string> profile_chain;
  project::FeatureSets feature_sets;
  std::filesystem::path effective_build_root, effective_copy_to, compiler;
  project::CSourceBuildResult cs_build;
  std::vector<std::string> interop_libraries;
  std::vector<std::filesystem::path> interop_archives;
  std::optional<project::ProjectArtifacts> integration;
  bool strict_build = false;
  bool library_build = false;
  project::LinkInputs project_links;

 private:
  [[nodiscard]] std::expected<void, project::Error> Resolve(
      ProjectOptions& options, ProjectReport& report, bool prepare,
      const std::filesystem::path& logical_root);
  [[nodiscard]] std::expected<void, project::Error> PrepareSources(
      const ProjectOptions& options, const ProjectReport& report,
      const std::filesystem::path& custom_cache_root, bool prepare);
  [[nodiscard]] std::expected<void, project::Error> PrepareBindings(
      const ProjectOptions& options, ProjectReport& report, bool prepare,
      bool check_or_lint);
  [[nodiscard]] std::expected<void, project::Error> PrepareCompilation(
      const ProjectOptions& options, ProjectReport& report);
  [[nodiscard]] std::expected<void, project::Error> ResolveLinks(
      const ProjectReport& report,
      const std::filesystem::path& custom_cache_root);
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROJECT_PLAN_H_
