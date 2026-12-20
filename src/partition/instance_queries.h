#ifndef AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_
#define AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_

#include <string>

#include "model/function.h"
#include "model/program.h"
#include "model/type.h"

namespace crux {

// Shared by substitution, expression rechecks and replay.
int MaxSymbolInFn(const Function& fn);
bool CanQueryStorageLayout(const Program& program, const Type& type,
                           int depth = 0);
const std::string& RecheckMode();
bool RecheckDisabled();

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_INSTANCE_QUERIES_H_
