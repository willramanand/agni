#pragma once

#include <filesystem>
#include <vector>

#include "source/input_probe.h"

namespace crux
{
struct Unit;
struct SourcePlan;
namespace modules_internal
{
// Resolve active file and directory literals in source order. Each failed
// literal reports its own diagnostic and leaves an empty recovered node.
void ResolveEmbeds(Unit& unit, const std::filesystem::path& moduleRoot, const SourcePlan* sourcePlan,
                   std::vector<InputProbe>& inputLog);
} // namespace modules_internal
} // namespace crux
