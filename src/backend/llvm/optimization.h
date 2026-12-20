#ifndef AGNI_SRC_BACKEND_LLVM_OPTIMIZATION_H_
#define AGNI_SRC_BACKEND_LLVM_OPTIMIZATION_H_

#include <llvm-c/TargetMachine.h>

#include <string>

namespace Agni {

struct EmitOptions;
// P2 a6: one optimization level's LLVM settings (pass pipeline +
// PipelineTuningOptions + the target machine's codegen level).
struct OptRecipe {
  std::string pipeline;
  LLVMCodeGenOptLevel codegen = LLVMCodeGenLevelNone;
  bool loop_vectorize = false, slp_vectorize = false, interleave = false,
       unroll = false;
};
// The recipe `EmitObject` runs for `options` (the AGNI_INTERNAL_O1_PIPELINE A/B
// hook at level 1:
// `<pipeline>[;cg=none|less|default|aggressive][;vec][;slp][;interleave][;unroll]`).
// Empty pipeline -> the hook text is malformed (EmitObject reports it).
OptRecipe SelectOptRecipe(const EmitOptions& options);

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_OPTIMIZATION_H_
