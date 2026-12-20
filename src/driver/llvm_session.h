#ifndef AGNI_SRC_DRIVER_LLVM_SESSION_H_
#define AGNI_SRC_DRIVER_LLVM_SESSION_H_

#include "backend/llvm/emit.h"

namespace crux {

// Register daemon eviction once and select resident or command-line reuse
// limits for the emission about to run.
LlvmPoolPolicy DriverLlvmPool();

}  // namespace crux

#endif  // AGNI_SRC_DRIVER_LLVM_SESSION_H_
