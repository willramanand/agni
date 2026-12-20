#pragma once

#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Agni {

class Instantiator;
struct Function;
struct Partition;
struct Program;
struct Type;

// The same provider ordering and layout roots are used for copied and
// separately owned instances.
void CollectNamedTypes(const Type& t, std::set<std::string>& out);
void SortUniqueGenericProviders(
    std::vector<std::pair<size_t, const Function*>>& providers);
void AssignInstanceShards(const Program& program,
                          const Instantiator& instantiator, Partition& result);

}  // namespace Agni
