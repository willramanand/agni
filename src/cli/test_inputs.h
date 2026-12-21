#ifndef AGNI_SRC_CLI_TEST_INPUTS_H_
#define AGNI_SRC_CLI_TEST_INPUTS_H_

#include <filesystem>
#include <string>
#include <vector>

#include "package/Features.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::cli {
std::vector<std::filesystem::path> CollectTestPrograms(
    const std::filesystem::path& root);

// Single-program and bundled test packages share the same import alias
// and feature inheritance in test, check, lint and fix.
class TestPackage {
 public:
  explicit TestPackage(const project::Graph& base);
  const std::string& Alias() const { return alias_; }
  bool HasAlias() const { return valid_alias_; }

  void AddFeatures(project::FeatureSets& features) const;
  project::Graph GraphFor(
      const std::filesystem::path& entry,
      const std::filesystem::path& bundle_directory = {}) const;

 private:
  const project::Graph& base_;
  std::string alias_;
  bool valid_alias_;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_TEST_INPUTS_H_
