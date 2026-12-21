#pragma once
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "partition/Reachability.hpp"

namespace Agni
{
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
struct PartitionInputs
{
    [[nodiscard]]
    auto Prepare(const FileRequest& fileRequest, const FilePlan& filePlan, Program& program,
                 const NoopProbe& inputProbe, const WarmRecheck& warm, SnapshotPlan& snapshots,
                 SummaryPlan& summaryPlan, Timings& timings) -> std::expected<Partition, ReachabilityError>;
    std::vector<std::string> m_UnitInputs;
    std::filesystem::path m_SummaryReachFile;
    std::optional<SummaryReachMap> m_SummaryReach;
    std::optional<SummaryReachMap> m_StdReach;
};
} // namespace Agni
