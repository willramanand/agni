#ifndef AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_
#define AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_

#include <expected>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project {
struct Graph;
struct ProjectArtifacts;
}  // namespace Agni::Project

namespace Agni::cli {
struct RuntimeSidecar {
  const std::filesystem::path& source;
  const std::filesystem::path& cache_root;
  int opt;
  const std::string& sanitize_key;
  const std::string& effective_lto;
  bool effective_dev_shared_deps;
};

struct ProductPublication {
  const Project::Graph& graph;
  const std::filesystem::path& root;
  std::filesystem::path copy_to;
  const Project::ProjectArtifacts* integration;
  bool verbose;
  std::mutex& verbose_mu;

  [[nodiscard]] std::expected<void, Project::Error> GuardMetadata(
      const std::filesystem::path& written, const char* what) const;
  [[nodiscard]] std::expected<void, Project::Error> Preflight(
      const std::filesystem::path& destination) const;
  [[nodiscard]] std::expected<void, Project::Error> Publish(
      const std::filesystem::path& destination, const std::string& header,
      const RuntimeSidecar& runtime, std::vector<std::string>& copied) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_
