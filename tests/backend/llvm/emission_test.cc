#include <llvm-c/TargetMachine.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

#include "backend/llvm/emit.h"
#include "backend/llvm/llvm_api.h"
#include "backend/llvm/optimization.h"
#include "backend/llvm/ownership.h"
#include "base/hash.h"
#include "platform/environment.h"
#include "target.hpp"

namespace {
constexpr char kPipeline[] = "AGNI_INTERNAL_O1_PIPELINE";

void Require(bool ok, const char* context) {
  if (!ok) {
    std::fprintf(stderr, "LLVM emission contract failed at %s\n", context);
    std::exit(EXIT_FAILURE);
  }
}

crux::EmitResult EmitFixture(const crux::EmitOptions& options,
                             crux::LlvmPoolPolicy pool = {}) {
  const auto& api = crux::GetLlvmApi();
  crux::LlvmModule owned(api);
  owned.module =
      api.LLVMModuleCreateWithNameInContext("fixture", owned.context);
  auto* i32 = api.LLVMInt32TypeInContext(owned.context);
  auto* fn = api.LLVMAddFunction(owned.module, "value",
                                 api.LLVMFunctionType(i32, nullptr, 0, 0));
  const crux::OwnedLlvm builder(api.LLVMCreateBuilderInContext(owned.context),
                                api.LLVMDisposeBuilder);
  api.LLVMPositionBuilderAtEnd(
      builder.handle,
      api.LLVMAppendBasicBlockInContext(owned.context, fn, "entry"));
  api.LLVMBuildRet(builder.handle, api.LLVMConstInt(i32, 42, 0));
  return crux::EmitObject(owned.module, options, pool);
}

void CheckMachineReuse() {
  static int hits = 0;
  const crux::LlvmPoolPolicy resident{true, []() noexcept { ++hits; }};
  const crux::LlvmPoolPolicy cli{false, resident.note_reuse};
  crux::EmitOptions options;
  options.triple = crux::host_target().llvm_triple;
  options.optimize = true;
  options.opt_level = 1;
  crux::EvictTargetMachinePool();
  Require(EmitFixture(options, resident).error.empty() && hits == 0,
          "initial target");
  Require(EmitFixture(options, resident).error.empty() && hits == 1,
          "resident reuse");
  Require(EmitFixture(options, cli).error.empty() && hits == 1,
          "no CLI hit report");
  Require(crux::ProcessVariable(kPipeline, "unknown-pass-name").Apply(),
          "set unknown pass");
  const auto failed = EmitFixture(options, resident);
  Require(failed.object.empty() && !failed.error.empty() && hits == 2,
          "failed pass");
  Require(crux::ProcessVariable(kPipeline).Apply(), "reset after failure");
  Require(EmitFixture(options, resident).error.empty() && hits == 2,
          "discard failed machine");
  Require(EmitFixture(options, resident).error.empty() && hits == 3,
          "recovered machine reusable");
  crux::EvictTargetMachinePool();
  Require(EmitFixture(options, resident).error.empty() && hits == 3,
          "evict cached machine");
}

void CheckRecipes() {
  Require(crux::ProcessVariable(kPipeline).Apply(), "clear override");
  crux::EmitOptions options;
  options.triple = crux::host_target().llvm_triple;
  options.verify_after_passes = true;
  for (int level = 0; level <= 3; ++level) {
    options.optimize = level != 0;
    options.opt_level = level;
    for (bool thin : {false, true}) {
      options.thin_lto = thin;
      const auto recipe = crux::SelectOptRecipe(options);
      const bool bitcode = thin && level > 0;
      const auto expected =
          std::string(bitcode ? "thinlto-pre-link<O" : "default<O") +
          std::to_string(level) + ">";
      Require(recipe.pipeline == expected, "selected pass pipeline");
      Require(recipe.codegen == (level == 0   ? LLVMCodeGenLevelNone
                                 : level == 1 ? LLVMCodeGenLevelLess
                                 : level == 2 ? LLVMCodeGenLevelDefault
                                              : LLVMCodeGenLevelAggressive),
              "code generation level");
      Require(recipe.unroll == (level > 0) &&
                  recipe.loop_vectorize == (level > 1) &&
                  recipe.slp_vectorize == (level > 1) &&
                  recipe.interleave == (level > 1),
              "tuning flags");
      const auto cold = EmitFixture(options);
      Require(cold.error.empty() && !cold.object.empty(), "cold emission");
      Require(cold.object.starts_with("BC\xc0\xde") == bitcode,
              "object vs bitcode");
      const auto reused = EmitFixture(options);
      Require(reused.error.empty() && reused.object == cold.object,
              "warm reuse");
      crux::EvictTargetMachinePool();
      const auto fresh = EmitFixture(options);
      Require(fresh.error.empty() && fresh.object == cold.object,
              "emission after eviction");
      std::printf("%d %d %s\n", level, thin,
                  crux::HashHex(cold.object).c_str());
    }
  }
  options.opt_level = 1;
  options.thin_lto = false;
  Require(crux::ProcessVariable(kPipeline,
                                "default<O1>;cg=none;vec;slp;interleave;unroll")
              .Apply(),
          "set override");
  const auto custom = crux::SelectOptRecipe(options);
  Require(custom.codegen == LLVMCodeGenLevelNone && custom.unroll &&
              custom.loop_vectorize && custom.slp_vectorize &&
              custom.interleave,
          "custom recipe");
  for (const char* bad : {"a b", "default<O1>;bad", "default<O1>;cg=bogus"}) {
    Require(crux::ProcessVariable(kPipeline, bad).Apply(),
            "set malformed override");
    const auto result = EmitFixture(options);
    Require(result.object.empty() &&
                result.error == "AGNI_INTERNAL_O1_PIPELINE: malformed recipe",
            "malformed recipe");
  }
  Require(crux::ProcessVariable(kPipeline).Apply(), "clear override");
}
}  // namespace
int main() {
  try {
    CheckRecipes();
    CheckMachineReuse();
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
