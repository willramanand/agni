#ifndef AGNI_SRC_DRIVER_ARTIFACT_VALIDATION_H_
#define AGNI_SRC_DRIVER_ARTIFACT_VALIDATION_H_

#include <expected>
#include <filesystem>

#include "model/SummaryStale.hpp"

namespace Agni {
struct BodySummaries;
struct BuildIdentity;
struct CacheState;
struct CguArtifacts;
struct CHeader;
struct FilePlan;
struct FileRequest;
struct Partition;
struct Program;
struct SnapshotPlan;
struct Timings;
class UnitInputs;
struct WarmRecheck;

// Borrowed for a single build. Validation fills the ordered artifact slots,
// records missing objects and checks all required link products. A stale
// summary must restart the attempt before any emission or publication.
struct ArtifactValidation {
  const FileRequest& file_request;
  const FilePlan& file_plan;
  const BuildIdentity& build_identity;
  const Program& program;
  const Partition& cgus;
  const std::filesystem::path& cache;
  SnapshotPlan& snapshots;
  CacheState& cache_state;
  CguArtifacts& artifacts;
  Timings& timings;

  [[nodiscard]] std::expected<bool, SummaryStale> Run(
      const CHeader& library_header, UnitInputs& unit_input,
      bool require_notices, const BodySummaries* summaries,
      const WarmRecheck& warm) const;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_ARTIFACT_VALIDATION_H_
