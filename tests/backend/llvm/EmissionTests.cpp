#include <llvm-c/TargetMachine.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Optimization.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/Targets.hpp"
#include "base/Hash.hpp"
#include "platform/Environment.hpp"
#include "Target.hpp"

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
    options.m_Triple = Agni::HostTarget().m_LlvmTriple;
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
    options.m_Triple = Agni::HostTarget().m_LlvmTriple;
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

auto EmitModuleIr(const std::string& ir, const Agni::EmitOptions& options) -> Agni::EmitResult
{
    const auto& api = Agni::GetLlvmApi();
    Agni::LlvmModule owned(api);
    const Agni::LlvmBuffer k_Buffer(api, ir, "fixture.ll");
    char* parseMessage = nullptr;
    const bool k_Failed =
        api.m_LlvmParseIrInContext2(owned.m_Context, k_Buffer.m_Buffer, &owned.m_Module, &parseMessage);
    const std::string k_ParseError = Agni::TakeLlvmMessage(api, parseMessage, "");
    Require(!k_Failed && owned.m_Module != nullptr, ("parse IR fixture: " + k_ParseError).c_str());
    return Agni::EmitObject(owned.m_Module, options);
}

void CheckLoadLlvmApiClearsOnFailure()
{
    Agni::LlvmApi table = Agni::GetLlvmApi();
    Require(table.m_LlvmGetVersion != nullptr && table.m_LlvmContextCreate != nullptr, "populated table");
    Require(!Agni::LoadLlvmApi(std::filesystem::path("relative/LLVM-C.dll"), table).empty(), "relative path refused");
    Require(table.m_LlvmGetVersion == nullptr && table.m_LlvmContextCreate == nullptr,
            "relative path failure clears api");

    table = Agni::GetLlvmApi();
    Require(!Agni::LoadLlvmApi({}, table).empty(), "empty path refused");
    Require(table.m_LlvmGetVersion == nullptr && table.m_LlvmContextCreate == nullptr, "empty path failure clears api");

    table = Agni::GetLlvmApi();
    const std::filesystem::path k_Missing =
        std::filesystem::temp_directory_path() / "agni-nonexistent-llvm-library-cr275.dll";
    Require(!Agni::LoadLlvmApi(k_Missing, table).empty(), "missing library refused");
    Require(table.m_LlvmGetVersion == nullptr && table.m_LlvmContextCreate == nullptr,
            "missing library failure clears api");
}

void CheckRemarkClassificationIgnoresSymbols()
{
    static constexpr char k_Ir[] = R"(
define i32 @missed_helper(i32 %x) {
entry:
  %r = add i32 %x, 7
  ret i32 %r
}
define i32 @slp_caller(i32 %x) {
entry:
  %r = call i32 @missed_helper(i32 %x)
  ret i32 %r
}
)";
    Agni::EmitOptions options;
    options.m_Triple = Agni::HostTarget().m_LlvmTriple;
    options.m_Optimize = true;
    options.m_OptLevel = 2;
    options.m_CaptureRemarks = true;
    const auto k_All = EmitModuleIr(k_Ir, options);
    Require(k_All.m_Error.empty() && !k_All.m_Object.empty(), "remark emission succeeded");
    bool sawInline = false;
    for (const auto& remark : k_All.m_Remarks)
    {
        if (remark.m_Message.find("missed_helper") != std::string::npos &&
            remark.m_Message.find("inlined into") != std::string::npos &&
            remark.m_Message.find("slp_caller") != std::string::npos)
        {
            sawInline = true;
            Require(remark.m_Pass == "inline", "inline pass not hijacked by caller symbol 'slp'");
            Require(remark.m_Decision == "applied", "inline decision not hijacked by callee symbol 'missed'");
            Require(remark.m_Function == "slp_caller", "inline remark caller extracted");
        }
    }
    Require(sawInline, "observed inline remark for missed_helper -> slp_caller");

    options.m_ExplainInlining = true;
    const auto k_Filtered = EmitModuleIr(k_Ir, options);
    Require(k_Filtered.m_Error.empty() && !k_Filtered.m_Object.empty(), "filtered remark emission succeeded");
    bool sawFiltered = false;
    for (const auto& remark : k_Filtered.m_Remarks)
    {
        if (remark.m_Pass == "inline" && remark.m_Decision == "applied" && remark.m_Function == "slp_caller")
        {
            sawFiltered = true;
        }
    }
    Require(sawFiltered, "explain-inlining keeps remark for slp_caller");
}

void CheckUnavailableTargetReturnsFalse()
{
    Require(!Agni::InitializeLlvmTarget("bogus-unknown-none"), "unsupported triple returns false");
    Require(Agni::InitializeLlvmTarget(Agni::HostTarget().m_LlvmTriple), "host triple initializes");
}

void CheckDiagnosticErrorSuppressesOutput()
{
    static constexpr char k_BadAsmIr[] = R"(
define void @bad_asm() {
entry:
  call void asm sideeffect ".error \22agni-u028\22", ""()
  ret void
}
)";
    Agni::EmitOptions options;
    options.m_Triple = Agni::HostTarget().m_LlvmTriple;
    options.m_PgoMode = Agni::PgoMode::Off;
    options.m_CaptureRemarks = false;
    const auto k_Quiet = EmitModuleIr(k_BadAsmIr, options);
    Require(k_Quiet.m_Object.empty() && !k_Quiet.m_Error.empty(), "non-PGO diagnostic error fails emission");

    options.m_CaptureRemarks = true;
    options.m_Optimize = true;
    options.m_OptLevel = 1;
    const auto k_WithRemarks = EmitModuleIr(k_BadAsmIr, options);
    Require(k_WithRemarks.m_Object.empty() && !k_WithRemarks.m_Error.empty(),
            "diagnostic error with remarks enabled fails emission");
}
} // namespace
auto main() -> int
{
    CheckLoadLlvmApiClearsOnFailure();
    CheckUnavailableTargetReturnsFalse();
    CheckRecipes();
    CheckMachineReuse();
    CheckRemarkClassificationIgnoresSymbols();
    CheckDiagnosticErrorSuppressesOutput();
    return 0;
}
