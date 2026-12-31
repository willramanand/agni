#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "model/SummaryStale.hpp"

namespace Agni
{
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
struct TargetDescription;
struct Timings;
class UnitInputs;
struct WarmRecheck;

// Inspects a freshly linked staged ELF binary or static archive before publication:
// checks ELF64/LSB, machine architecture, PIE PT_INTERP vs DSO no PT_INTERP + SONAME,
// zero host/Windows library contamination, and every archive member architecture.
[[nodiscard]]
auto ValidateLinkedArtifact(const std::filesystem::path& stagedOutput, const TargetDescription& target,
                            std::string_view libraryKind, bool isTestBuild, bool isCrossLink,
                            std::string_view expectedSoname, const std::vector<std::string>& forbiddenSubstrings = {})
    -> std::expected<void, std::string>;

// Borrowed for a single build. Validation fills the ordered artifact slots,
// records missing objects and checks all required link products. A stale
// summary must restart the attempt before any emission or publication.
struct ArtifactValidation
{
    const FileRequest& m_FileRequest;
    const FilePlan& m_FilePlan;
    const BuildIdentity& m_BuildIdentity;
    const Program& m_Program;
    const Partition& m_Cgus;
    const std::filesystem::path& m_Cache;
    SnapshotPlan& m_Snapshots;
    CacheState& m_CacheState;
    CguArtifacts& m_Artifacts;
    Timings& m_Timings;

    [[nodiscard]]
    auto Run(const CHeader& libraryHeader, UnitInputs& unitInput, bool requireNotices, const BodySummaries* summaries,
             const WarmRecheck& warm, bool isRetry = false) const -> std::expected<bool, SummaryStale>;
};
} // namespace Agni
