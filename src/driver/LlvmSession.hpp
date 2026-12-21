#pragma once

#include "backend/llvm/Emit.hpp"

namespace Agni
{

// Register daemon eviction once and select resident or command-line reuse
// limits for the emission about to run.
auto DriverLlvmPool() -> LlvmPoolPolicy;

} // namespace Agni
