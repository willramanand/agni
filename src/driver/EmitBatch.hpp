#pragma once
#include <expected>
#include <filesystem>
#include <optional>

#include "base/Digest.hpp"
#include "model/SummaryStale.hpp"
#include "progress.hpp"

namespace Agni
{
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
struct EmissionBatch
{
    const FilePlan& m_FilePlan;
    const IrFaultPlan& m_FaultPlan;
    const Program& m_Program;
    const Partition& m_Cgus;
    const CHeader& m_LibraryHeader;
    const std::filesystem::path& m_Cache;
    const std::filesystem::path& m_Staging;
    const std::filesystem::path& m_StagedIr;
    const std::filesystem::path& m_StagedIrs;
    const Digest& m_Secret;
    UnitInputs& m_UnitInput;
    CguArtifacts& m_Artifacts;

    [[nodiscard]]
    auto Run(FileSession& session, std::optional<progress::Scope>& codegenStage) const
        -> std::expected<void, SummaryStale>;
};
} // namespace Agni
