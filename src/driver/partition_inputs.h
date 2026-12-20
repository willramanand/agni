#ifndef AGNI_SRC_DRIVER_PARTITION_INPUTS_H_
#define AGNI_SRC_DRIVER_PARTITION_INPUTS_H_
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "partition/Reachability.hpp"

namespace Agni {
struct FileRequest;
struct FilePlan;
struct NoopProbe;
struct WarmRecheck;
struct SnapshotPlan;
struct SummaryPlan;
struct Program;
struct Partition;
struct Timings;

// Keep reachability and input digests alive through publication. Validate
// skipped units before allowing the backend to use their stored summaries.
struct PartitionInputs {
  [[nodiscard]] std::expected<Partition, ReachabilityError> Prepare(
      const FileRequest& file_request, const FilePlan& file_plan,
      Program& program, const NoopProbe& input_probe, const WarmRecheck& warm,
      SnapshotPlan& snapshots, SummaryPlan& summary_plan, Timings& timings);
  std::vector<std::string> unit_inputs;
  std::filesystem::path summary_reach_file;
  std::optional<SummaryReachMap> summary_reach;
  std::optional<SummaryReachMap> std_reach;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_PARTITION_INPUTS_H_
