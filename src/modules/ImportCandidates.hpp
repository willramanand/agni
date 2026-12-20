#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "modules/Candidate.hpp"

namespace Agni
{
struct SourcePlan;

// Append the local path, any dependency path, then the shipped candidate.
// Guesses are speculative. The serial walk still decides which import wins.
void AppendImportCandidates(const std::filesystem::path& moduleRoot, const std::filesystem::path& standardRoot,
                            const SourcePlan* sourcePlan, const std::string& packageId, const std::string& logicalName,
                            std::vector<ModuleCandidate>& candidates);
} // namespace Agni
