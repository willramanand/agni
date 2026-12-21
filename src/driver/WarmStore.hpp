#pragma once

#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{
struct BodySummaries;
struct Program;
struct Source;
struct WarmRecheck;

// Build-only state borrowed until publication. A new cache entry takes
// ownership of the vectors and the reachability map, but copies predictions.
struct WarmBuildData
{
    const Digest& m_Secret;
    std::vector<std::string>& m_UnitInputs;
    std::vector<std::string>& m_SourceFingerprints;
    std::vector<Digest>& m_SavedSourceDigests;
    std::optional<SummaryReachMap>& m_SummaryReach;
    const BodySummaries* m_Summaries;
};

// Final operation after diagnostics. A successful store consumes source
// and program together. Check-only calls have no build hashes to publish.
void StoreWarmProgram(WarmRecheck& warm, Source& source, Program& program, WarmBuildData* build = nullptr);
} // namespace Agni
