#include "driver/EmitUnit.hpp"

#include <llvm-c/Analysis.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "backend/IrFailure.hpp"
#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "cache/Products.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LlvmSession.hpp"
#include "lowering/api/Emit.hpp"
#include "model/SummaryStale.hpp"
#include "Noop.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
// Test-only (perf gate tests): AGNI_INTERNAL_SLOW_LLVM_IR_MS=N (decimal, <=
// 600000) makes the llvm_ir stage busy-wait N ms. A spin, not a sleep: the gate
// compares child-tree CPU time, which a sleeping process would not raise.
// Anything else (empty, non-digits, too large) is ignored.
auto SlowLlvmIrMs() -> std::uint64_t
{
    constexpr std::uint64_t k_Ceiling = 600000;
    const auto k_RawEnv = TryEnvironmentValue("AGNI_INTERNAL_SLOW_LLVM_IR_MS");
    const auto k_Raw = k_RawEnv ? *k_RawEnv : std::optional<std::string>{};
    if (!k_Raw || k_Raw->empty() || k_Raw->size() > 6)
    {
        return 0;
    }
    std::uint64_t value = 0;
    for (const char k_C : *k_Raw)
    {
        if (k_C < '0' || k_C > '9')
        {
            return 0;
        }
        value = value * 10 + static_cast<std::uint64_t>(k_C - '0');
    }
    return value <= k_Ceiling ? value : 0;
}
void SpinFor(std::uint64_t milliseconds)
{
    const auto k_Until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    volatile std::uint64_t sink = 0;
    while (std::chrono::steady_clock::now() < k_Until)
    {
        sink = sink + 1;
    }
}

} // namespace
void RunSlowIrHook()
{
    SpinFor(SlowLlvmIrMs());
}
auto ObjectName(std::size_t index) -> std::string
{
    return "cgu-" + std::to_string(index) + ".o";
}
auto IrName(std::size_t index) -> std::string
{
    return std::to_string(index) + ".ll";
}

auto UnitEmission::EmitLlvm(std::size_t cgu, const LoweringOptions& options, bool runSlowSpin,
                            CguOutcome& outcome) const -> bool
{
    const auto k_Fault = m_FaultPlan.Mode();
    outcome.m_Ran = true;
    std::optional<LlvmModule> built;
    auto started = std::chrono::steady_clock::now();
    {
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            outcome.m_InternalError = k_ApiRes.error();
            return false;
        }
        built.emplace(**k_ApiRes);
        const auto& api = built->m_Api;
        if (k_Fault == IrFault::Text && cgu == 0)
        {
            if (auto parsed = m_FaultPlan.ParseText(cgu, m_Program, m_Cgus, options, m_StagedIr, *built,
                                                    outcome.m_FaultedText, outcome.m_ParseError);
                !parsed)
            {
                if (parsed.error().m_SummaryStale)
                {
                    outcome.m_SummaryStale = true;
                    return false;
                }
                outcome.m_InternalError = parsed.error().m_Message;
                return false;
            }
        }
        else
        {
            Lowering::LowerFailureKind failure = Lowering::LowerFailureKind::None;
            Lowering::LowerDiagnostic diag;
            auto lowered = LowerToLlvm(m_Program, m_Cgus, cgu, options, built->m_Context, false, &outcome.m_Counts,
                                       &failure, &diag);
            if (!lowered)
            {
                if (failure == Lowering::LowerFailureKind::SummaryStale)
                {
                    outcome.m_SummaryStale = true;
                    return false;
                }
                if (failure == Lowering::LowerFailureKind::Diagnostic)
                {
                    outcome.m_Diagnostic = std::move(diag);
                    return false;
                }
                outcome.m_InternalError = lowered.error();
                return false;
            }
            built->m_Module = *lowered;
        }
        // Once per build: in the first CGU it rebuilds (reused ones never lower).
        if (runSlowSpin)
        {
            RunSlowIrHook();
        }
        if (built->m_Module)
        {
            char* message = nullptr;
            if (api.m_LlvmVerifyModule(built->m_Module, LLVMReturnStatusAction, &message))
            {
                outcome.m_VerifyError = TakeLlvmMessage(api, message, "no diagnostic");
            }
            else if (message)
            {
                api.m_LlvmDisposeMessage(message);
            }
        }
        if (m_FileRequest.m_EmitLlvm && outcome.m_ParseError.empty() && outcome.m_VerifyError.empty())
        {
            if (m_FilePlan.m_AddressSanitizer || m_FilePlan.m_ThreadSanitizer)
            {
                // H1.5 (D513): the kept IR is the module the asan pass gets, with
                // its `sanitize_address` attributes (the TextSink prints them
                // too, D689); sanitize off keeps the TextSink text (G5 snapshots).
                const OwnedLlvm k_Printed(api.m_LlvmPrintModuleToString(built->m_Module), api.m_LlvmDisposeMessage);
                if (auto wr = TryWriteWholeFile(m_StagedIrs / IrName(cgu), k_Printed.m_Handle); !wr)
                {
                    outcome.m_InternalError = wr.error();
                    return false;
                }
            }
            else
            {
                auto text = LlvmIr(m_Program, m_Cgus, cgu, options);
                if (!text.Ok())
                {
                    if (text.SummaryStale())
                    {
                        outcome.m_SummaryStale = true;
                        return false;
                    }
                    if (text.HasDiagnostic())
                    {
                        outcome.m_Diagnostic = std::move(text.m_Diagnostic);
                        return false;
                    }
                    outcome.m_InternalError = text.m_Message;
                    return false;
                }
                if (auto wr = TryWriteWholeFile(m_StagedIrs / IrName(cgu), text.m_Text); !wr)
                {
                    outcome.m_InternalError = wr.error();
                    return false;
                }
            }
        }
    }
    outcome.m_LlvmIrMs = ElapsedMs(started);
    if (!outcome.m_ParseError.empty() || !outcome.m_VerifyError.empty())
    {
        return false;
    }
    if (m_CheckSinksEnabled)
    {
        // Test-only (ctest ir-sink-equivalence, D22): the LlvmSink must build what
        // the TextSink prints, and the builder must count what the text holds.
        started = std::chrono::steady_clock::now();
        auto textOut = LlvmIr(m_Program, m_Cgus, cgu, options);
        if (!textOut.Ok())
        {
            if (textOut.SummaryStale())
            {
                outcome.m_SummaryStale = true;
                return false;
            }
            if (textOut.HasDiagnostic())
            {
                outcome.m_Diagnostic = std::move(textOut.m_Diagnostic);
                return false;
            }
            outcome.m_InternalError = textOut.m_Message;
            return false;
        }
        auto text = std::move(textOut.m_Text);
        Counters printed;
        printed.CountIr(text);
        if (printed.m_FunctionsLowered != outcome.m_Counts.m_Functions ||
            printed.m_IrInstructions != outcome.m_Counts.m_Instructions)
        {
            outcome.m_SinkMismatch = "IR counts differ: text " + std::to_string(printed.m_FunctionsLowered) +
                                     " defines, " + std::to_string(printed.m_IrInstructions) +
                                     " instructions vs builder " + std::to_string(outcome.m_Counts.m_Functions) + ", " +
                                     std::to_string(outcome.m_Counts.m_Instructions);
        }
        else
        {
            InjectSinkFault(text, k_Fault);
            outcome.m_SinkMismatch = CheckSinks(m_Program, m_Cgus, cgu, options, text);
        }
        outcome.m_SinkCheckMs = ElapsedMs(started);
        if (!outcome.m_SinkMismatch.empty())
        {
            return false;
        }
    }
    started = std::chrono::steady_clock::now();
    if (k_Fault == IrFault::LlvmCrash && cgu == m_CrashCgu)
    {
        RaiseCrashForTest();
    }
    if (k_Fault == IrFault::LlvmAbort && cgu == m_CrashCgu)
    {
        AbortForTest();
    }
    const bool k_EmitAsm = !m_FileRequest.m_EmitAsmPath.empty();
    const bool k_CaptureRemarks = m_FileRequest.m_ExplainInlining || m_FileRequest.m_ExplainVectorization ||
                                  !m_FileRequest.m_OptimizationReportPath.empty();
    auto emitted = EmitObject(built->m_Module,
                              {m_FilePlan.m_Triple, m_FilePlan.m_Optimize, true, m_CheckSinksEnabled,
                               m_FilePlan.m_AddressSanitizer, m_FilePlan.m_Fuzzer, m_FilePlan.m_ThreadSanitizer,
                               LlvmTargetCpu(m_FilePlan.m_Build), LlvmTargetFeatures(m_FilePlan.m_Build),
                               m_FileRequest.m_OptLevel, m_FilePlan.m_ThinLto, k_EmitAsm, m_CaptureOptIr,
                               k_CaptureRemarks, m_FileRequest.m_ExplainInlining, m_FileRequest.m_ExplainVectorization,
                               m_FilePlan.m_PgoMode, m_FilePlan.m_PgoPath},
                              DriverLlvmPool());
    outcome.m_LlvmPassesMs = emitted.m_LlvmPassesMs;
    outcome.m_LlvmMcEmitMs = emitted.m_LlvmMcEmitMs;
    outcome.m_RemarksAvailable = emitted.m_RemarksAvailable;
    outcome.m_Assembly = std::move(emitted.m_Assembly);
    outcome.m_OptIr = std::move(emitted.m_OptIr);
    for (auto& remark : emitted.m_Remarks)
    {
        remark.m_CguIndex = cgu;
    }
    outcome.m_OptRemarks = std::move(emitted.m_Remarks);
    if (emitted.m_Error.empty())
    {
        if (auto wr = TryWriteWholeFile(m_Staging / ObjectName(cgu), emitted.m_Object); !wr)
        {
            outcome.m_InternalError = wr.error();
            return false;
        }
        outcome.m_Digest = ProductDigest(m_Secret, emitted.m_Object);
        outcome.m_Size = emitted.m_Object.size();
    }
    outcome.m_EmitError = std::move(emitted.m_Error);
    built.reset();
    outcome.m_ObjectGenerationMs = ElapsedMs(started);
    return outcome.m_EmitError.empty();
}
} // namespace Agni
