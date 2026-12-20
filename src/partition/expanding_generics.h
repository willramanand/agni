#ifndef AGNI_SRC_PARTITION_EXPANDING_GENERICS_H_
#define AGNI_SRC_PARTITION_EXPANDING_GENERICS_H_

#include <unordered_set>

#include "model/function.h"
#include "model/program.h"

namespace Agni {

// Generic calls whose parameter substitution can grow on recursion.
std::unordered_set<const Function*> ExpandingGenerics(const Program& program);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_EXPANDING_GENERICS_H_
