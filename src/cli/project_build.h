#ifndef AGNI_SRC_CLI_PROJECT_BUILD_H_
#define AGNI_SRC_CLI_PROJECT_BUILD_H_

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"
#include "package/PackageGraph.hpp"
#include "target.hpp"

namespace Agni {
struct TargetDescription;
}

namespace Agni::Project {
struct ProjectArtifacts;
struct CSourceBuildResult;
}  // namespace Agni::Project

namespace Agni::cli {
struct CompileResult;
struct CompilerTransport;
struct ProjectOptions;
struct ProjectReport;

#ifdef _WIN32
inline constexpr char kExecutableSuffix[] = ".exe";
#else
inline constexpr char kExecutableSuffix[] = "";
#endif

enum class CompileKind { kProgram, kUnitTests, kBenchmarks };

// One worker owns the destination and constructs its own command and output.
struct CompileTask {
  const Project::Graph& graph;
  const Project::FeatureSets& active_features;
  std::filesystem::path destination;
  CompileKind kind = CompileKind::kProgram;
  bool suppress_tty_progress = false;
  std::uint32_t daemon_pool_slot = 0;
  bool skip_run = false;
};

// The driver owns these inputs until every worker has joined. A test program's
// task graph can differ from the graph providing workspace profiles and links.
struct ProjectBuild {
  const ProjectOptions& options;
  const Project::Graph& package_graph;
  std::string_view command;
  bool json;
  bool checking;
  bool strict_build;
  const std::filesystem::path& root;
  const std::filesystem::path& custom_cache_root;
  const std::filesystem::path& effective_build_root;
  const std::filesystem::path& effective_copy_to;
  const std::vector<std::string>& profile_chain;
  const TargetDescription& selected;
  const Project::LinkInputs& project_links;
  const Project::CSourceBuildResult& cs_build;
  std::span<const std::string> interop_libraries;
  std::span<const std::filesystem::path> interop_archives;
  const Project::ProjectArtifacts* integration;
  const std::string& fuzz_directory;
  const std::string& fuzz_target;
  const CompilerTransport& transport;

  [[nodiscard]] std::expected<CompileResult, Project::Error> Compile(
      CompileTask task) const;
  // Record the entry package's compilation on the driver thread. Test
  // workers use Compile directly and return their individual results.
  [[nodiscard]] std::expected<int, Project::Error> CompilePrimary(
      ProjectReport& report, const Project::FeatureSets& features,
      std::filesystem::path destination, CompileKind kind) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROJECT_BUILD_H_
