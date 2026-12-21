#ifndef AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
#define AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#include "base/Digest.hpp"
#include "cache/Products.hpp"

namespace Agni {
struct BuildIdentity;
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct RemoveOnExit;
struct ScratchDirectory;
struct SharedDependencies;
struct Source;
struct Timings;

// Capture the staged executable under the output lock. Publish required
// side products before replacing the output, then its stamp and notices.
// The driver retains cleanup guards for all staging paths on failure.
struct LinkPublication {
  const FileRequest& file_request;
  const FilePlan& file_plan;
  const BuildIdentity& build_identity;
  const LinkRuntime& runtime;
  const CguArtifacts& artifacts;
  CacheState& cache_state;
  const ScratchDirectory& staging;
  const RemoveOnExit& staged_output;
  const RemoveOnExit& staged_implib;
  const RemoveOnExit& staged_pdb;
  const std::filesystem::path& staged_runtime;
  const std::filesystem::path& staged_irs;
  const std::filesystem::path& cache;
  const std::string& reload_nonce;
  bool is_reloadable;

  [[nodiscard]] std::expected<Digest, std::string> Publish(
      Source& source, Timings& timings, const SharedDependencies& shared,
      std::optional<FileDigest>& linked_product) const;

 private:
  [[nodiscard]] std::expected<void, std::string> PublishIr() const;
  [[nodiscard]] std::expected<void, std::string> PublishRuntime() const;
  [[nodiscard]] std::expected<void, std::string> PublishPdb() const;
  [[nodiscard]] std::expected<void, std::string> PublishSanitizer() const;
  [[nodiscard]] std::expected<void, std::string> PublishImportLibrary() const;
  [[nodiscard]] std::expected<void, std::string> PublishSharedDependencies(
      const SharedDependencies& shared) const;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
