#pragma once

#include <vector>

namespace Agni
{

class Instantiator;
struct Program;
struct Partition;

// True for each instance eligible for a canonical standard-library shard.
// User code, unknown symbols and transitively dependent callers stay local.
auto ClassifyStandardInstances(const Program& program, const Instantiator& instantiator, const Partition& result)
    -> std::vector<bool>;

} // namespace Agni
