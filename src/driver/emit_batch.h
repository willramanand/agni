#ifndef AGNI_SRC_DRIVER_EMIT_BATCH_H_
#define AGNI_SRC_DRIVER_EMIT_BATCH_H_
#include <expected>
#include <filesystem>
#include <optional>

#include "base/Digest.hpp"
#include "model/SummaryStale.hpp"
#include "progress.hpp"

namespace Agni {
struct CHeader;
struct CguArtifacts;
struct FilePlan;
struct FileSession;
class IrFaultPlan;
struct Partition;
struct Program;
class UnitInputs;

// The caller owns the staging directory, output cleanup and progress scope.
// This batch borrows their paths until the last worker joins.
struct EmissionBatch {
  const FilePlan& file_plan;
  const IrFaultPlan& fault_plan;
  const Program& program;
  const Partition& cgus;
  const CHeader& library_header;
  const std::filesystem::path& cache;
  const std::filesystem::path& staging;
  const std::filesystem::path& staged_ir;
  const std::filesystem::path& staged_irs;
  const Digest& secret;
  UnitInputs& unit_input;
  CguArtifacts& artifacts;

  [[nodiscard]] std::expected<void, SummaryStale> Run(
      FileSession& session,
      std::optional<progress::Scope>& codegen_stage) const;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_EMIT_BATCH_H_
