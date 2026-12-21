#ifndef AGNI_SRC_CLI_FIX_COMMAND_H_
#define AGNI_SRC_CLI_FIX_COMMAND_H_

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

namespace Agni {
struct TargetDescription;
struct ProcessOutput;
}  // namespace Agni

namespace Agni::cli {
struct ProjectBuildOptions;
struct ProjectFixOptions;
struct ProjectReport;

// All references borrow the project driver's state for this command. No files
// are replaced until the entire edit set has passed validation.
struct FixRequest {
  const std::filesystem::path& root;
  const project::Graph& graph;
  const project::FeatureSets& feature_sets;
  const std::vector<std::string>& profile_chain;
  const std::filesystem::path& custom_cache_root;
  bool custom_cache;
  const TargetDescription& selected;
  const ProjectBuildOptions& build;
  const std::string& cpu;
  const std::vector<std::string>& target_features;
  const std::string& priority_flag;
  const std::vector<std::pair<std::string, std::string>>& diag_environment;

  [[nodiscard]] std::expected<int, project::Error> RunMigration(
      const ProjectFixOptions& options, ProjectReport& report) const;
  [[nodiscard]] std::expected<int, project::Error> RunFix(
      bool dry_run, const std::set<std::string>& code_filters,
      bool include_tests, const std::vector<project::Graph>& test_graphs,
      const project::FeatureSets& test_feature_sets,
      ProjectReport& report) const;

 private:
  [[nodiscard]] std::expected<ProcessOutput, project::Error> Check(
      const project::Graph& inputs, const project::FeatureSets& features,
      const char* diagnostics_version, bool unit_tests = false) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_FIX_COMMAND_H_
