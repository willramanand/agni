#ifndef AGNI_SRC_DRIVER_SUMMARY_PLAN_H_
#define AGNI_SRC_DRIVER_SUMMARY_PLAN_H_
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "model/BodySummaries.hpp"

namespace Agni {
struct FileRequest;
struct FilePlan;
struct BuildIdentity;
struct NoopProbe;
struct Timings;
struct SnapshotPlan;
struct SummaryReachMap;
struct Program;
struct Partition;
enum class IrFault;

struct SummaryOptions {
  bool warm;
  bool retry;
  IrFault fault;
};

// All inputs are borrowed through publication. Each absent map represents
// a build that has no reachability predictions for that domain.
struct SummaryProducts {
  const Program& program;
  const Partition& cgus;
  const std::vector<std::optional<std::vector<std::string>>>& callees;
  const std::vector<std::string>& unit_inputs;
  const std::filesystem::path& summary_reach_file;
  const SummaryReachMap* summary_reach;
  const SummaryReachMap* std_reach;
  bool use_store;
};

// Read predictions before loading modules and publish completed facts only
// after code generation. The program borrows bodies during checking.
struct SummaryPlan {
  explicit SummaryPlan(const std::filesystem::path& cache_root,
                       std::filesystem::path slot);
  SummaryPlan(const SummaryPlan&) = delete;
  SummaryPlan& operator=(const SummaryPlan&) = delete;
  [[nodiscard]] std::expected<void, std::string> Read(
      const FileRequest& file_request, const FilePlan& file_plan,
      const BuildIdentity& build_identity, const NoopProbe& input_probe,
      SnapshotPlan& snapshots, Timings& timings, SummaryOptions options);
  [[nodiscard]] std::expected<void, std::string> Publish(
      const FileRequest& file_request, SnapshotPlan& snapshots,
      Timings& timings, const SummaryProducts& products);
  const std::filesystem::path request_slot;
  const std::filesystem::path summary_file;
  const std::filesystem::path summary_size_file;
  std::optional<BodySummaries> bodies;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_SUMMARY_PLAN_H_
