#ifndef AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_

#include <filesystem>
#include <string>
#include <vector>

namespace crux::project {
struct Graph;
// One invocation owns a prepared set of runtime artifacts. Check both
// destinations before compilation and repeat checks immediately before writing.
struct ProjectArtifacts {
  std::filesystem::path runtime, bundle, cache;
  bool cached = false;
  const char* phase = "veyl";
  void Preflight(const std::filesystem::path& binary,
                 const std::filesystem::path& copy_to) const;
  void Deploy(const std::filesystem::path& binary,
              const std::filesystem::path& copy_to,
              std::vector<std::string>& copied) const;
};
ProjectArtifacts PrepareProjectInputs(Graph& graph, bool release,
                                      const std::string& target);
}  // namespace crux::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_PROJECT_BUILD_H_
