#pragma once

#include <llvm-c/TargetMachine.h>

#include <string>

namespace Agni
{

struct EmitOptions;
// P2 a6: one optimization level's LLVM settings (pass pipeline +
// PipelineTuningOptions + the target machine's codegen level).
struct OptRecipe
{
    std::string m_Pipeline;
    LLVMCodeGenOptLevel m_Codegen = LLVMCodeGenLevelNone;
    bool m_LoopVectorize = false, m_SlpVectorize = false, m_Interleave = false, m_Unroll = false;
};
// The recipe `EmitObject` runs for `options` (the AGNI_INTERNAL_O1_PIPELINE A/B
// hook at level 1:
// `<pipeline>[;cg=none|less|default|aggressive][;vec][;slp][;interleave][;unroll]`).
// Empty pipeline -> the hook text is malformed (EmitObject reports it).
auto SelectOptRecipe(const EmitOptions& options) -> OptRecipe;

} // namespace Agni
