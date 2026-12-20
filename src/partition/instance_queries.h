#ifndef AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_
#define AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_

#include <string>

#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

// Shared by substitution, expression rechecks and replay.
int MaxSymbolInFn(const Function& fn);
bool CanQueryStorageLayout(const Program& program, const Type& type,
                           int depth = 0);
const std::string& RecheckMode();
bool RecheckDisabled();

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_
