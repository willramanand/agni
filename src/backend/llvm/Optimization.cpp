#include "backend/llvm/Optimization.hpp"

#include <llvm-c/TargetMachine.h>

#include <cstddef>
#include <string>

#include "backend/llvm/Emit.hpp"
#include "platform/O1Pipeline.hpp"

namespace Agni {

namespace {
// LLVM 23 new pass manager pipeline string for ThinLTO pre-link at optimization
// level `opt_level` (1 -> thinlto-pre-link<O1>, 2 -> thinlto-pre-link<O2>, 3 ->
// thinlto-pre-link<O3>).
std::string ThinLtoPipeline(int opt_level) {
  if (opt_level == 1) {
    return "thinlto-pre-link<O1>";
  }
  if (opt_level >= 3) {
    return "thinlto-pre-link<O3>";
  }
  return "thinlto-pre-link<O2>";
}
}  // namespace
OptRecipe SelectOptRecipe(const EmitOptions& options) {
  if (!options.optimize) {
    return {"default<O0>"};
  }
  if (options.opt_level != 1) {
    const auto codegen = options.opt_level >= 3 ? LLVMCodeGenLevelAggressive
                                                : LLVMCodeGenLevelDefault;
    if (options.thin_lto) {
      return {
          ThinLtoPipeline(options.opt_level), codegen, true, true, true, true};
    }
    return {options.opt_level >= 3 ? "default<O3>" : "default<O2>",
            codegen,
            true,
            true,
            true,
            true};
  }
  const std::string text = O1PipelineOverride();
  if (!O1PipelineValid(text)) {
    return {};
  }
  if (text.empty()) {
    // D-P2.36: O1 IR + CodeGenOpt::Less + loop unrolling. Unrolling off made
    // the 100k codegen 22x slower (SelectionDAG on the O1 IR) and SIMD
    // loops 1.5x slower; the vectorizers bought nothing on the kernels
    // (history.md#fast-builds-p2 Notes `### a6`).
    return {options.thin_lto ? ThinLtoPipeline(1) : std::string("default<O1>"),
            LLVMCodeGenLevelLess,
            false,
            false,
            false,
            true};
  }
  // A/B hook: `<pipeline>;cg=..;vec;slp;interleave;unroll` (unknown tokens ->
  // malformed).
  OptRecipe recipe{text.substr(0, text.find(';')), LLVMCodeGenLevelLess};
  for (size_t at = text.find(';'); at != std::string::npos;) {
    const size_t end = text.find(';', at + 1);
    const std::string token = text.substr(at + 1, end - at - 1);
    if (token == "cg=none") {
      recipe.codegen = LLVMCodeGenLevelNone;
    } else if (token == "cg=less") {
      recipe.codegen = LLVMCodeGenLevelLess;
    } else if (token == "cg=default") {
      recipe.codegen = LLVMCodeGenLevelDefault;
    } else if (token == "cg=aggressive") {
      recipe.codegen = LLVMCodeGenLevelAggressive;
    } else if (token == "vec") {
      recipe.loop_vectorize = true;
    } else if (token == "slp") {
      recipe.slp_vectorize = true;
    } else if (token == "interleave") {
      recipe.interleave = true;
    } else if (token == "unroll") {
      recipe.unroll = true;
    } else {
      return {};
    }
    at = end;
  }
  return recipe;
}

}  // namespace Agni
