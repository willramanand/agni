#ifndef AGNI_SRC_PLATFORM_O1_PIPELINE_H_
#define AGNI_SRC_PLATFORM_O1_PIPELINE_H_

#include <string>
#include <string_view>

namespace Agni {

// The AGNI_INTERNAL_O1_PIPELINE text (empty = the shipped O1 recipe).
std::string O1PipelineOverride();
// P2 a7: a recipe is printable ASCII without spaces, <= 1 KiB (it reaches
// newline-joined fingerprints: cache_slot, the link identity); anything else is
// malformed.
bool O1PipelineValid(std::string_view recipe);

}  // namespace Agni

#endif  // AGNI_SRC_PLATFORM_O1_PIPELINE_H_
