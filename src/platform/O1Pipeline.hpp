#pragma once

#include <string>
#include <string_view>

namespace Agni
{

// The AGNI_INTERNAL_O1_PIPELINE text (empty = the shipped O1 recipe).
auto O1PipelineOverride() -> std::string;
// P2 a7: a recipe is printable ASCII without spaces, <= 1 KiB (it reaches
// newline-joined fingerprints: cache_slot, the link identity); anything else is
// malformed.
auto O1PipelineValid(std::string_view recipe) -> bool;

} // namespace Agni
