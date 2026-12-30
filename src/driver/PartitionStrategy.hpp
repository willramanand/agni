#pragma once

#include "partition/CodegenUnits.hpp"

namespace Agni
{

// AGNI_INTERNAL_O2_CGUS=whole selects a single module. The returned
// strategy name participates in persistent cache keys.
enum class O2Cgus
{
    Whole,
    Module
};
auto GetO2Cgus() -> O2Cgus;
auto O2CgusName(O2Cgus strategy) -> const char*;

// Read AGNI_INTERNAL_INSTANCES once, on the first build eligible for shards.
auto GetInstancePlacement() -> InstancePlacement;

} // namespace Agni
