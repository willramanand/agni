#pragma once

#include <filesystem>
#include <vector>

#include "modules/Discovery.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{
struct Unit;
struct SourcePlan;
namespace modules_internal
{
// Resolve active file and directory literals in source order. Each failed
// literal reports its own diagnostic and leaves an empty recovered node.
[[nodiscard]] LoadOutcome ResolveEmbeds(Unit& unit, const std::filesystem::path& moduleRoot,
                                        const SourcePlan* sourcePlan,
                                        std::vector<InputProbe>& inputLog);
} // namespace modules_internal
} // namespace Agni
