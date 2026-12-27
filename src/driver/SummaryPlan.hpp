#pragma once
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "cache/FnReusePlan.hpp"
#include "cache/FnSummary.hpp"
#include "model/BodySummaries.hpp"

namespace Agni
{
struct FileRequest;
struct FilePlan;
struct BuildIdentity;
struct NoopProbe;
struct Timings;
struct SnapshotPlan;
struct SummaryReachMap;
struct Program;
struct Partition;
struct Source;
enum class IrFault;

struct SummaryOptions
{
    bool m_Warm;
    bool m_Retry;
    IrFault m_Fault;
};

// All inputs are borrowed through publication. Each absent map represents
// a build that has no reachability predictions for that domain.
struct SummaryProducts
{
    const Program& m_Program;
    const Partition& m_Cgus;
    const std::vector<std::optional<std::vector<std::string>>>& m_Callees;
    const std::vector<std::string>& m_UnitInputs;
    const std::filesystem::path& m_SummaryReachFile;
    const SummaryReachMap* m_SummaryReach;
    const SummaryReachMap* m_StdReach;
    bool m_UseStore;
};

// Read predictions before loading modules and publish completed facts only
// after code generation. The program borrows bodies during checking.
struct SummaryPlan
{
    explicit SummaryPlan(const std::filesystem::path& cacheRoot, std::filesystem::path slot);
    SummaryPlan(const SummaryPlan&) = delete;
    auto operator=(const SummaryPlan&) -> SummaryPlan& = delete;
    [[nodiscard]]
    auto Read(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
              const NoopProbe& inputProbe, SnapshotPlan& snapshots, Timings& timings, SummaryOptions options)
        -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PrepareFnReuse(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const NoopProbe& inputProbe, Program& program, Timings& timings, bool warmReused, bool retry,
                        bool syntaxFailed, IrFault fault) -> std::expected<void, std::string>;
    [[nodiscard]]
    auto VerifyFnReuse(const Program& program, Source& source) const -> bool;
    [[nodiscard]]
    auto Publish(const FileRequest& fileRequest, SnapshotPlan& snapshots, Timings& timings,
                 const SummaryProducts& products) -> std::expected<void, std::string>;
    const std::filesystem::path k_RequestSlot;
    const std::filesystem::path k_SummaryFile;
    const std::filesystem::path k_SummarySizeFile;
    std::optional<BodySummaries> m_Bodies;
    FnReuseMode m_FnReuseMode = FnReuseMode::Off;
    Digest m_FnReuseSecret{};
    Digest m_FnReuseContextDigest{};
    std::filesystem::path m_FnSummarySlot;
    std::filesystem::path m_FnSummaryFile;
    std::optional<FnSummaryFile> m_LoadedFnSummaries;
    std::optional<FnReusePlan> m_FnReusePlan;
};

auto PublishFnSummaries(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const Program& program, const Source& source, const BodySummaries* summaries,
                        const Timings& timings, const FnReusePlan* appliedPlan = nullptr) -> bool;
} // namespace Agni
