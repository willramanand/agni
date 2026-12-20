#ifndef AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
#define AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

#include "base/digest.h"
#include "cache/products.h"

namespace crux {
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

  Digest Publish(Source& source, Timings& timings,
                 const SharedDependencies& shared,
                 std::optional<FileDigest>& linked_product) const;

 private:
  void PublishIr() const;
  void PublishRuntime() const;
  void PublishPdb() const;
  void PublishSanitizer() const;
  void PublishImportLibrary() const;
  void PublishSharedDependencies(const SharedDependencies& shared) const;
};
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_LINK_PUBLICATION_H_
