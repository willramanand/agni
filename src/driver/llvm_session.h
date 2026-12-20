#ifndef AGNI_SRC_DRIVER_LLVM_SESSION_H_
#define AGNI_SRC_DRIVER_LLVM_SESSION_H_

#include "backend/llvm/Emit.hpp"

namespace Agni {

// Register daemon eviction once and select resident or command-line reuse
// limits for the emission about to run.
LlvmPoolPolicy DriverLlvmPool();

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_LLVM_SESSION_H_
