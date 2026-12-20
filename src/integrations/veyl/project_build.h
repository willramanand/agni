#ifndef AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/error.h"

namespace crux::project {
struct Graph;
// One invocation owns a prepared set of runtime artifacts. Check both
// destinations before compilation and repeat checks immediately before writing.
struct ProjectArtifacts {
  std::filesystem::path runtime, bundle, cache;
  bool cached = false;
  const char* phase = "veyl";
  [[nodiscard]] std::expected<void, Error> TryPreflight(
      const std::filesystem::path& binary,
      const std::filesystem::path& copy_to) const;
  void Preflight(const std::filesystem::path& binary,
                 const std::filesystem::path& copy_to) const;
  [[nodiscard]] std::expected<void, Error> TryDeploy(
      const std::filesystem::path& binary, const std::filesystem::path& copy_to,
      std::vector<std::string>& copied) const;
  void Deploy(const std::filesystem::path& binary,
              const std::filesystem::path& copy_to,
              std::vector<std::string>& copied) const;
};
[[nodiscard]] std::expected<ProjectArtifacts, Error> TryPrepareProjectInputs(
    Graph& graph, bool release, const std::string& target);
ProjectArtifacts PrepareProjectInputs(Graph& graph, bool release,
                                      const std::string& target);
}  // namespace crux::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_
