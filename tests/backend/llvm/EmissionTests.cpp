#include <llvm-c/TargetMachine.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Optimization.hpp"
#include "backend/llvm/Ownership.hpp"
#include "base/Hash.hpp"
#include "platform/Environment.hpp"
#include "target.hpp"

namespace
{
constexpr char k_Pipeline[] = "AGNI_INTERNAL_O1_PIPELINE";

void Require(bool ok, const char* context)
{
    if (!ok)
    {
        std::fprintf(stderr, "LLVM emission contract failed at %s\n", context);
        std::exit(EXIT_FAILURE);
    }
}

auto EmitFixture(const Agni::EmitOptions& options, Agni::LlvmPoolPolicy pool = {}) -> Agni::EmitResult
{
    const auto& api = Agni::GetLlvmApi();
    Agni::LlvmModule owned(api);
    owned.m_Module = api.m_LlvmModuleCreateWithNameInContext("fixture", owned.m_Context);
    auto* i32 = api.m_LlvmInt32TypeInContext(owned.m_Context);
    auto* fn = api.m_LlvmAddFunction(owned.m_Module, "value", api.m_LlvmFunctionType(i32, nullptr, 0, 0));
    const Agni::OwnedLlvm k_Builder(api.m_LlvmCreateBuilderInContext(owned.m_Context), api.m_LlvmDisposeBuilder);
    api.m_LlvmPositionBuilderAtEnd(k_Builder.m_Handle,
                                   api.m_LlvmAppendBasicBlockInContext(owned.m_Context, fn, "entry"));
    api.m_LlvmBuildRet(k_Builder.m_Handle, api.m_LlvmConstInt(i32, 42, 0));
    return Agni::EmitObject(owned.m_Module, options, pool);
}

void CheckMachineReuse()
{
    static int hits = 0;
    const Agni::LlvmPoolPolicy k_Resident{true, []() noexcept
                                          {
                                              ++hits;
                                          }};
    const Agni::LlvmPoolPolicy k_Cli{false, k_Resident.m_NoteReuse};
    Agni::EmitOptions options;
    options.m_Triple = Agni::host_target().llvm_triple;
    options.m_Optimize = true;
    options.m_OptLevel = 1;
    Agni::EvictTargetMachinePool();
    Require(EmitFixture(options, k_Resident).m_Error.empty() && hits == 0, "initial target");
    Require(EmitFixture(options, k_Resident).m_Error.empty() && hits == 1, "resident reuse");
    Require(EmitFixture(options, k_Cli).m_Error.empty() && hits == 1, "no CLI hit report");
    Require(Agni::ProcessVariable(k_Pipeline, "unknown-pass-name").Apply(), "set unknown pass");
    const auto k_Failed = EmitFixture(options, k_Resident);
    Require(k_Failed.m_Object.empty() && !k_Failed.m_Error.empty() && hits == 2, "failed pass");
    Require(Agni::ProcessVariable(k_Pipeline).Apply(), "reset after failure");
    Require(EmitFixture(options, k_Resident).m_Error.empty() && hits == 2, "discard failed machine");
    Require(EmitFixture(options, k_Resident).m_Error.empty() && hits == 3, "recovered machine reusable");
    Agni::EvictTargetMachinePool();
    Require(EmitFixture(options, k_Resident).m_Error.empty() && hits == 3, "evict cached machine");
}

void CheckRecipes()
{
    Require(Agni::ProcessVariable(k_Pipeline).Apply(), "clear override");
    Agni::EmitOptions options;
    options.m_Triple = Agni::host_target().llvm_triple;
    options.m_VerifyAfterPasses = true;
    for (int level = 0; level <= 3; ++level)
    {
        options.m_Optimize = level != 0;
        options.m_OptLevel = level;
        for (const bool k_Thin : {false, true})
        {
            options.m_ThinLto = k_Thin;
            const auto k_Recipe = Agni::SelectOptRecipe(options);
            const bool k_Bitcode = k_Thin && level > 0;
            const auto k_Expected =
                std::string(k_Bitcode ? "thinlto-pre-link<O" : "default<O") + std::to_string(level) + ">";
            Require(k_Recipe.m_Pipeline == k_Expected, "selected pass pipeline");
            Require(k_Recipe.m_Codegen == (level == 0   ? LLVMCodeGenLevelNone
                                           : level == 1 ? LLVMCodeGenLevelLess
                                           : level == 2 ? LLVMCodeGenLevelDefault
                                                        : LLVMCodeGenLevelAggressive),
                    "code generation level");
            Require(k_Recipe.m_Unroll == (level > 0) && k_Recipe.m_LoopVectorize == (level > 1) &&
                        k_Recipe.m_SlpVectorize == (level > 1) && k_Recipe.m_Interleave == (level > 1),
                    "tuning flags");
            const auto k_Cold = EmitFixture(options);
            Require(k_Cold.m_Error.empty() && !k_Cold.m_Object.empty(), "cold emission");
            Require(k_Cold.m_Object.starts_with("BC\xc0\xde") == k_Bitcode, "object vs bitcode");
            const auto k_Reused = EmitFixture(options);
            Require(k_Reused.m_Error.empty() && k_Reused.m_Object == k_Cold.m_Object, "warm reuse");
            Agni::EvictTargetMachinePool();
            const auto k_Fresh = EmitFixture(options);
            Require(k_Fresh.m_Error.empty() && k_Fresh.m_Object == k_Cold.m_Object, "emission after eviction");
            std::printf("%d %d %s\n", level, k_Thin, Agni::HashHex(k_Cold.m_Object).c_str());
        }
    }
    options.m_OptLevel = 1;
    options.m_ThinLto = false;
    Require(Agni::ProcessVariable(k_Pipeline, "default<O1>;cg=none;vec;slp;interleave;unroll").Apply(), "set override");
    const auto k_Custom = Agni::SelectOptRecipe(options);
    Require(k_Custom.m_Codegen == LLVMCodeGenLevelNone && k_Custom.m_Unroll && k_Custom.m_LoopVectorize &&
                k_Custom.m_SlpVectorize && k_Custom.m_Interleave,
            "custom recipe");
    for (const char* bad : {"a b", "default<O1>;bad", "default<O1>;cg=bogus"})
    {
        Require(Agni::ProcessVariable(k_Pipeline, bad).Apply(), "set malformed override");
        const auto k_Result = EmitFixture(options);
        Require(k_Result.m_Object.empty() && k_Result.m_Error == "AGNI_INTERNAL_O1_PIPELINE: malformed recipe",
                "malformed recipe");
    }
    Require(Agni::ProcessVariable(k_Pipeline).Apply(), "clear override");
}
} // namespace
auto main() -> int
{
    try
    {
        CheckRecipes();
        CheckMachineReuse();
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
