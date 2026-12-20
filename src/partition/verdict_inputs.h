#ifndef AGNI_SRC_PARTITION_VERDICT_INPUTS_H_
#define AGNI_SRC_PARTITION_VERDICT_INPUTS_H_

#include <vector>

#include "base/Digest.hpp"
#include "partition/verdict_dependencies.h"

namespace Agni {

class Instantiator;
struct Program;
struct Partition;

// Compute inputs for each instance in placement order. Transitive dependencies
// are added separately once every local input is available.
std::vector<InstanceVerdictKeyInputs> BuildVerdictInputs(
    const Program& program, const Instantiator& inst, const Partition& result,
    const Digest& slot_key);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_VERDICT_INPUTS_H_
