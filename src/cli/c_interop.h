#ifndef AGNI_SRC_CLI_C_INTEROP_H_
#define AGNI_SRC_CLI_C_INTEROP_H_

#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "target.hpp"

namespace Agni {
struct TargetDescription;
}

namespace Agni::cli {
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropPrepared {
  std::vector<Project::CImport> entry_c_imports;
  std::map<std::string, std::vector<Project::CImport>> per_pkg_c_imports;
  std::vector<std::string> link_libraries;
  std::vector<std::filesystem::path> link_archives;
  std::vector<Project::CImportLock> lock_rows;
  std::set<std::string> lock_names;
};

// Binding discovery reads a resolved graph. The caller owns the graph and
// attaches generated packages only after the lock checks succeed.
struct CInteropRequest {
  const Project::Graph& graph;
  const TargetDescription& target;
  const Project::FeatureSets& feature_sets;
  const std::vector<std::string>& profile_chain;
  const std::filesystem::path& root;
  const std::filesystem::path& exe_dir;
  const std::vector<std::filesystem::path>& test_files;
  bool allow_generate;
  bool locked;
  bool vendor;
  bool test_command;

  [[nodiscard]] std::expected<CInteropPrepared, Project::Error> Prepare() const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_C_INTEROP_H_
