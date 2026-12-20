#ifndef AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_
#define AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace crux::project {
struct Graph;
struct ProjectArtifacts;
}  // namespace crux::project

namespace crux::cli {
struct RuntimeSidecar {
  const std::filesystem::path& source;
  const std::filesystem::path& cache_root;
  int opt;
  const std::string& sanitize_key;
  const std::string& effective_lto;
  bool effective_dev_shared_deps;
};

struct ProductPublication {
  const project::Graph& graph;
  const std::filesystem::path& root;
  std::filesystem::path copy_to;
  const project::ProjectArtifacts* integration;
  bool verbose;
  std::mutex& verbose_mu;

  void GuardMetadata(const std::filesystem::path& written,
                     const char* what) const;
  void Preflight(const std::filesystem::path& destination) const;
  void Publish(const std::filesystem::path& destination,
               const std::string& header, const RuntimeSidecar& runtime,
               std::vector<std::string>& copied) const;
};
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_PRODUCT_PUBLICATION_H_
