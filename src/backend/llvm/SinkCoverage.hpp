#pragma once

#include <llvm-c/Types.h>

#include <string>

#include "target/ObjectFormat.hpp"

namespace Agni
{
struct LlvmApi;

// Emits LLVM source-based coverage mapping metadata (__llvm_covmap / __llvm_covfun /
// __llvm_prf_names) and llvm.instrprof.increment counter calls on statements and
// branches for every defined function in the module that carries source debug locations.
// Returns an empty string on success or an error message on failure.
auto EmitSourceCoverageMapping(const LlvmApi& api, LLVMModuleRef module, ObjectFormat format) -> std::string;
} // namespace Agni
