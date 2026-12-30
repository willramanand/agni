#include "backend/llvm/Optimization.hpp"

#include <llvm-c/TargetMachine.h>

#include <cstddef>
#include <string>

#include "backend/llvm/Emit.hpp"
#include "platform/O1Pipeline.hpp"

namespace Agni
{

namespace
{
// LLVM 23 new pass manager pipeline string for ThinLTO pre-link at optimization
// level `opt_level` (1 -> thinlto-pre-link<O1>, 2 -> thinlto-pre-link<O2>, 3 ->
// thinlto-pre-link<O3>).
auto ThinLtoPipeline(int optLevel) -> std::string
{
    if (optLevel == 1)
    {
        return "thinlto-pre-link<O1>";
    }
    if (optLevel >= 3)
    {
        return "thinlto-pre-link<O3>";
    }
    return "thinlto-pre-link<O2>";
}
} // namespace
auto SelectOptRecipe(const EmitOptions& options) -> OptRecipe
{
    if (!options.m_Optimize)
    {
        return {"default<O0>"};
    }
    if (options.m_OptLevel != 1)
    {
        const auto k_Codegen = options.m_OptLevel >= 3 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault;
        if (options.m_ThinLto)
        {
            return {ThinLtoPipeline(options.m_OptLevel), k_Codegen, true, true, true, true};
        }
        return {options.m_OptLevel >= 3 ? "default<O3>" : "default<O2>", k_Codegen, true, true, true, true};
    }
    const std::string k_Text = O1PipelineOverride();
    if (!O1PipelineValid(k_Text))
    {
        return {};
    }
    if (k_Text.empty())
    {
        // D-P2.36: O1 IR + CodeGenOpt::Less + loop unrolling. Unrolling off made
        // the 100k codegen 22x slower (SelectionDAG on the O1 IR) and SIMD
        // loops 1.5x slower; the vectorizers bought nothing on the kernels
        // (history.md#fast-builds-p2 Notes `### a6`).
        return {options.m_ThinLto ? ThinLtoPipeline(1) : std::string("default<O1>"),
                LLVMCodeGenLevelLess,
                false,
                false,
                false,
                true};
    }
    // A/B hook: `<pipeline>;cg=..;vec;slp;interleave;unroll` (unknown tokens ->
    // malformed).
    OptRecipe recipe{k_Text.substr(0, k_Text.find(';')), LLVMCodeGenLevelLess};
    for (size_t at = k_Text.find(';'); at != std::string::npos;)
    {
        const size_t k_End = k_Text.find(';', at + 1);
        const std::string k_Token = k_Text.substr(at + 1, k_End - at - 1);
        if (k_Token == "cg=none")
        {
            recipe.m_Codegen = LLVMCodeGenLevelNone;
        }
        else if (k_Token == "cg=less")
        {
            recipe.m_Codegen = LLVMCodeGenLevelLess;
        }
        else if (k_Token == "cg=default")
        {
            recipe.m_Codegen = LLVMCodeGenLevelDefault;
        }
        else if (k_Token == "cg=aggressive")
        {
            recipe.m_Codegen = LLVMCodeGenLevelAggressive;
        }
        else if (k_Token == "vec")
        {
            recipe.m_LoopVectorize = true;
        }
        else if (k_Token == "slp")
        {
            recipe.m_SlpVectorize = true;
        }
        else if (k_Token == "interleave")
        {
            recipe.m_Interleave = true;
        }
        else if (k_Token == "unroll")
        {
            recipe.m_Unroll = true;
        }
        else
        {
            return {};
        }
        at = k_End;
    }
    return recipe;
}

} // namespace Agni
