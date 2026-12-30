#pragma once

#include <vector>

#include "base/Digest.hpp"
#include "partition/VerdictDependencies.hpp"

namespace Agni
{

class Instantiator;
struct Program;
struct Partition;

// Compute inputs for each instance in placement order. Transitive dependencies
// are added separately once every local input is available.
auto BuildVerdictInputs(const Program& program, const Instantiator& inst, const Partition& result,
                        const Digest& slotKey) -> std::vector<InstanceVerdictKeyInputs>;

} // namespace Agni
