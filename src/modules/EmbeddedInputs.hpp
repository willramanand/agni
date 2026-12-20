#pragma once

#include <filesystem>
#include <vector>

#include "modules/Discovery.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{
struct Unit;
struct SourcePlan;
namespace ModulesInternal
{
// Resolve active file and directory literals in source order. Each failed
// literal reports its own diagnostic and leaves an empty recovered node.
[[nodiscard]]
auto ResolveEmbeds(Unit& unit, const std::filesystem::path& moduleRoot, const SourcePlan* sourcePlan,
                   std::vector<InputProbe>& inputLog) -> LoadOutcome;
} // namespace ModulesInternal
} // namespace Agni
