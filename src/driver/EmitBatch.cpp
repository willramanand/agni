#include "driver/EmitBatch.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/IrFailure.hpp"
#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Products.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/OutputPlan.hpp"
#include "ffi/CHeader.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/SummaryStale.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "StageTimer.hpp"
#include "support/count/ParseCount.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
auto MakeCrashEnvelope(FileSession& session, IrFault fault) -> CrashEnvelope
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto& active = session.m_Active;
    const auto& checks = session.m_Checks;
    // D24: from here to the object, an LLVM fatal error or a crash ends the
    // process with this E9001 report, formatted now so the handlers only write
    // it.
    const auto k_ReportText = [&](const std::string& message)
    {
        auto failed = checks;
        failed[active] = "failed";
        source.m_Diagnostics.push_back({"E9001", message, {0, 0}, std::nullopt});
        std::ostringstream text;
        source.Report(fileRequest.m_Json, failed, "build", fileRequest.m_Target, text, text, false,
                      fileRequest.m_Version);
        source.m_Diagnostics.pop_back();
        return text.str();
    };
    CrashEnvelope envelope;
    envelope.m_Fd = fileRequest.m_Json ? 1 : 2;
    envelope.m_Json = fileRequest.m_Json;
    envelope.m_RefaultForTest = fault == IrFault::LlvmFatalRefault;
    envelope.m_Crash = k_ReportText("internal compiler error: compiler crashed during code generation; "
                                    "please report");
    const std::string k_ReasonMark = "@agni-llvm-reason@";
    const auto k_Fatal = k_ReportText("internal compiler error: LLVM failed: " + k_ReasonMark + "; please report");
    const auto k_ReasonAt = k_Fatal.find(k_ReasonMark);
    envelope.m_FatalPrefix = k_Fatal.substr(0, k_ReasonAt);
    envelope.m_FatalSuffix = k_Fatal.substr(k_ReasonAt + k_ReasonMark.size());

    return envelope;
}

auto CguWeight(const FileRequest& fileRequest, const Partition& cgus, std::size_t cguIndex) -> std::uint64_t
{
    std::uint64_t weight = 0;
    for (const auto& entry : cgus.m_Cgus[cguIndex].m_Fns)
    {
        const Function& f = *entry.m_Function;
        if ((f.m_Test && !fileRequest.m_TestBuild) ||
            (f.m_Bench && !fileRequest.m_BenchBuild && !fileRequest.m_TestBuild) ||
            f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
        {
            continue;
        }
        const std::uint64_t k_Span =
            f.m_Span.m_End > f.m_Span.m_Start ? static_cast<std::uint64_t>(f.m_Span.m_End - f.m_Span.m_Start) : 0;
        weight += k_Span + 64;
    }
    return weight;
}
} // namespace

auto EmissionBatch::Run(FileSession& session, std::optional<Progress::Scope>& codegenStage) const
    -> std::expected<void, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    const auto k_Fault = m_FaultPlan.Mode();
    const auto k_CguCount = m_Cgus.m_Cgus.size();
    const bool k_Copying = m_Cgus.m_CrossUnitInline;
    const LoweringOptions k_LoweringOptions{
        fileRequest.m_TraceResources,
        k_Fault == IrFault::Type,
        k_Fault == IrFault::Width,
        k_Fault == IrFault::Verify,
        LlvmFatalFault(k_Fault),
        fileRequest.m_DebugLevel,
        fileRequest.m_Remap,
        m_FilePlan.m_AddressSanitizer,
        m_FilePlan.m_ThreadSanitizer,
        m_FilePlan.m_Fuzzer ? FuzzTargetFunction(m_Program, fileRequest.m_FuzzTarget)->m_LinkName : std::string(),
        m_FilePlan.m_UnsafeChecks,
        fileRequest.m_TestBuild,
        fileRequest.m_BenchBuild,
        (fileRequest.m_LibraryKind == "shared" || fileRequest.m_LibraryKind == "reloadable") &&
            std::string_view(m_FilePlan.m_Selected->m_Os) == "windows",
        m_LibraryHeader.m_AbiSymbol};
    const auto k_SinkCheckEnv = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
    const bool k_CheckSinksEnabled = k_SinkCheckEnv && *k_SinkCheckEnv == std::optional<std::string>("1");
    // A module LLVM rejects is a compiler bug (E9000): reported with a bounded
    // excerpt, its text (TextSink: the built module discards local names) kept,
    // bounded, as the slot's one failed-module.ll.
    const auto k_Reject = [&](const std::string& diagnostic, const std::string& text)
    {
        const auto k_Dump = FailedIrPath(m_Cache);
        std::string saved;
        if (auto wr = TryWriteWholeFile(m_StagedIr, text); !wr)
        {
            saved = "; IR not saved: " + wr.error();
        }
        else if (auto pub = TryPublishFile(m_StagedIr, k_Dump); !pub)
        {
            saved = "; IR not saved: " + pub.error();
        }
        else
        {
            saved = "; IR saved to " + k_Dump.string();
        }
        const auto k_Excerpt = IrErrorExcerpt(diagnostic, m_StagedIr.string(), k_Dump.filename().string());
        RecordFailure(source, Diagnostic{"E9000",
                                         "internal compiler error: LLVM rejected the generated IR: " +
                                             (k_Excerpt.empty() ? std::string("no diagnostic") : k_Excerpt) + saved +
                                             "; please report",
                                         {0, 0},
                                         source.Locate({0, 0})});
    };
    auto envelope = MakeCrashEnvelope(session, k_Fault);
    // Nothing to build (every object reused, the executable stale or missing), OR
    // every missed CGU handled by fast_x64: LLVM-C.dll is loaded lazily ONLY when
    // at least one CGU requires LLVM!
    std::optional<CrashGuard> crashGuard;
    std::optional<LlvmFatalScope> fatalScope;
    if (!m_Artifacts.m_Misses.empty())
    {
        const StageScope k_Setup("lowering_setup");
        crashGuard.emplace(std::move(envelope));
        SettleLoweringMemos(m_Program);
    }
    // Test-only: AGNI_INTERNAL_IR_FAULT_CGU=k moves the llvm-fatal / llvm-crash /
    // llvm-abort fault into CGU k (an index past the last injects nothing).
    // Default: llvm-fatal in the entry CGU, crash and abort in CGU 0.
    std::size_t crashCgu = 0;
    std::size_t fatalCgu = static_cast<std::size_t>(std::find_if(m_Cgus.m_Cgus.begin(), m_Cgus.m_Cgus.end(),
                                                                 [](const Cgu& unit)
                                                                 {
                                                                     return unit.m_Entry;
                                                                 }) -
                                                    m_Cgus.m_Cgus.begin());
    if (const auto k_ChosenEnv = TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU"); k_ChosenEnv && *k_ChosenEnv)
    {
        if (const auto k_Index = Agni::ParseCount(**k_ChosenEnv))
        {
            crashCgu = fatalCgu = *k_Index;
        }
    }
    std::vector<CguOutcome> outcomes(k_CguCount);
    const auto k_OptionsFor = [&](std::size_t cgu)
    {
        auto options = k_LoweringOptions;
        options.m_FatalFault = LlvmFatalFault(k_Fault) && cgu == fatalCgu;
        return options;
    };
    const UnitEmission k_Emission{fileRequest, m_FilePlan,  m_FaultPlan, m_Program,           m_Cgus,  m_Staging,
                                  m_StagedIr,  m_StagedIrs, m_Secret,    k_CheckSinksEnabled, crashCgu};
    const auto k_BuildCgu = [&](std::size_t cgu, bool runSlowSpin)
    {
        return k_Emission.EmitLlvm(cgu, k_OptionsFor(cgu), runSlowSpin, outcomes[cgu]);
    };
    codegenStage.emplace(Progress::Stage::Codegen, m_Artifacts.m_Misses.size());
    Progress::Add(Progress::g_State.m_Cached, k_CguCount - m_Artifacts.m_Misses.size());
    if (!m_Artifacts.m_Misses.empty())
    {
        // R10.3: schedule missed CGUs in Longest Processing Time first (LPT) order
        // across all opt levels so heavy instance shards or large modules never
        // tail the pool.
        std::vector<std::uint64_t> missWeights(m_Cgus.m_Cgus.size(), 0);
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            missWeights[k_Cgu] = CguWeight(fileRequest, m_Cgus, k_Cgu);
        }
        std::stable_sort(m_Artifacts.m_Misses.begin(), m_Artifacts.m_Misses.end(),
                         [&](std::size_t a, std::size_t b)
                         {
                             return missWeights[a] > missWeights[b];
                         });

        // Phase 5A: partition missed CGUs into fast_x64 candidates vs LLVM CGUs.
        // Run fast_x64 first without touching LLVM-C.dll; any CGU that hits an
        // unsupported construct seamlessly joins `llvm_misses`.
        const bool k_AllowFast = m_FilePlan.m_BackendKey == "fast" && k_Fault == IrFault::None;
        std::vector<std::size_t> fastCandidates;
        std::vector<std::size_t> llvmMisses;
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (k_AllowFast && FastX64Eligible(*m_FilePlan.m_Selected, fileRequest.m_OptLevel, k_OptionsFor(k_Cgu),
                                               m_Cgus.m_Cgus[k_Cgu], fileRequest.m_EmitLlvm, m_FilePlan.m_ThinLto,
                                               k_CheckSinksEnabled))
            {
                fastCandidates.push_back(k_Cgu);
            }
            else
            {
                llvmMisses.push_back(k_Cgu);
            }
        }
        bool slowSpinDone = false;
        timings.Measure(
            "cgu_codegen",
            [&]
            {
                if (!fastCandidates.empty())
                {
                    const std::size_t k_FastWorkers =
                        DefaultCodegenWorkers(fastCandidates.size(), fileRequest.m_OptLevel, fileRequest.m_Jobs);
                    (void)RunFrontendPool(
                        k_FastWorkers, fastCandidates.size(),
                        [&](std::size_t idx)
                        {
                            const std::size_t k_Cgu = fastCandidates[idx];
                            auto& outcome = outcomes[k_Cgu];
                            const auto k_Started = std::chrono::steady_clock::now();
                            auto res = EmitCguFastX64(m_Program, m_Cgus, k_Cgu, k_OptionsFor(k_Cgu));
                            if (!res.m_Supported && res.m_Failure != Lowering::LowerFailureKind::None)
                            {
                                if (res.m_Failure == Lowering::LowerFailureKind::SummaryStale)
                                {
                                    outcome.m_SummaryStale = true;
                                    return false;
                                }
                                if (res.m_Failure == Lowering::LowerFailureKind::Diagnostic && res.m_Diagnostic)
                                {
                                    outcome.m_Diagnostic = std::move(res.m_Diagnostic);
                                    return false;
                                }
                                outcome.m_InternalError = std::move(res.m_FallbackReason);
                                return false;
                            }
                            if (res.m_Supported)
                            {
                                double spinMs = 0.0;
                                if (k_Cgu == m_Artifacts.m_Misses.front())
                                {
                                    const auto k_SpinStarted = std::chrono::steady_clock::now();
                                    RunSlowIrHook();
                                    spinMs = ElapsedMs(k_SpinStarted);
                                }
                                const Progress::Step k_Step(nullptr);
                                if (auto wr = TryWriteWholeFile(m_Staging / ObjectName(k_Cgu), res.m_Object); !wr)
                                {
                                    outcome.m_InternalError = wr.error();
                                    return false;
                                }
                                outcome.m_Digest = ProductDigest(m_Secret, res.m_Object);
                                outcome.m_Size = res.m_Object.size();
                                outcome.m_Counts = std::move(res.m_Counts);
                                outcome.m_LlvmIrMs = res.m_LoweringMs + spinMs;
                                outcome.m_ObjectGenerationMs = res.m_EmitMs;
                                outcome.m_FastX64Ms = ElapsedMs(k_Started);
                                outcome.m_FastUsed = true;
                                outcome.m_Ran = true;
                            }
                            else
                            {
                                outcome.m_FastFallbackReason = std::move(res.m_FallbackReason);
                            }
                            return true;
                        });
                    bool fastFailed = false;
                    for (const unsigned long long k_Cgu : fastCandidates)
                    {
                        if (outcomes[k_Cgu].m_SummaryStale || outcomes[k_Cgu].m_Diagnostic.has_value() ||
                            outcomes[k_Cgu].m_InternalError.has_value())
                        {
                            // Do not fall back to LLVM on a stale summary or internal lowering
                            // error.
                            fastFailed = true;
                        }
                        else if (!outcomes[k_Cgu].m_FastUsed)
                        {
                            llvmMisses.push_back(k_Cgu);
                        }
                        else if (k_Cgu == m_Artifacts.m_Misses.front())
                        {
                            slowSpinDone = true;
                        }
                    }
                    if (fastFailed)
                    {
                        llvmMisses.clear();
                    }
                }
                if (!llvmMisses.empty())
                {
                    // Lazy LLVM-C.dll load + target setup ONLY when needed!
                    {
                        const StageScope k_LlvmSetup("cgu_codegen.llvm_setup");
                        const auto k_ApiRes = TryGetLlvmApi();
                        if (!k_ApiRes)
                        {
                            RecordFailure(source, Diagnostic{"E9000", k_ApiRes.error(), {0, 0}, source.Locate({0, 0})});
                            return;
                        }
                        fatalScope.emplace(**k_ApiRes);
                        InitializeLlvmTarget(m_FilePlan.m_Triple);
                        if (m_FilePlan.m_Fuzzer)
                        {
                            // D81: the `sancov-module` options are process-global cl::opts.
                            InitializeFuzzerCoverage();
                        }
                    }
                    std::stable_sort(llvmMisses.begin(), llvmMisses.end(),
                                     [&](std::size_t a, std::size_t b)
                                     {
                                         return missWeights[a] > missWeights[b];
                                     });
                    const std::size_t k_Workers =
                        DefaultCodegenWorkers(llvmMisses.size(), fileRequest.m_OptLevel, fileRequest.m_Jobs);
                    if (k_Workers > 1)
                    {
                        WarmLlvmParallelEmit(
                            {m_FilePlan.m_Triple, m_FilePlan.m_Optimize, true, false, m_FilePlan.m_AddressSanitizer,
                             m_FilePlan.m_Fuzzer, m_FilePlan.m_ThreadSanitizer, LlvmTargetCpu(m_FilePlan.m_Build),
                             LlvmTargetFeatures(m_FilePlan.m_Build), fileRequest.m_OptLevel, m_FilePlan.m_ThinLto},
                            DriverLlvmPool());
                    }
                    // Codegen lowers recursive AST/ConstEval/Borrow/Type graphs sized for
                    // the 256 MiB frontend stack (matching `-j 1`); use RunFrontendPool
                    // so parallel `-j N` builds never overflow an 8 MiB worker stack.
                    (void)RunFrontendPool(k_Workers, llvmMisses.size(),
                                          [&](std::size_t idx)
                                          {
                                              const std::size_t k_Cgu = llvmMisses[idx];
                                              const Progress::Step k_Step(nullptr);
                                              return k_BuildCgu(k_Cgu, !slowSpinDone && idx == 0);
                                          });
                }
            });
        // Report stale summaries and internal errors before scheduled outcome
        // checks so skipped LLVM/pool CGUs (!outcome.ran) never mask an earlier or
        // later failure.
        if (!source.m_Diagnostics.empty())
        {
            return {};
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (outcomes[k_Cgu].m_SummaryStale)
            {
                return std::unexpected(SummaryStale{});
            }
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (const auto& diag = outcomes[k_Cgu].m_Diagnostic)
            {
                const auto& d = *diag;
                const Source& locSrc = d.m_Source ? *d.m_Source : source;
                RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                return {};
            }
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (const auto& internalError = outcomes[k_Cgu].m_InternalError)
            {
                RecordFailure(source, Diagnostic{"E9000", *internalError, {0, 0}, source.Locate({0, 0})});
                return {};
            }
        }
        for (const unsigned long long k_Cgu : m_Artifacts.m_Misses)
        {
            const auto& outcome = outcomes[k_Cgu];
            timings.m_Stages["llvm_ir"] += outcome.m_LlvmIrMs;
            timings.m_Stages["object_generation"] += outcome.m_ObjectGenerationMs;
            timings.m_Stages["llvm_passes"] += outcome.m_LlvmPassesMs;
            timings.m_Stages["llvm_mc_emit"] += outcome.m_LlvmMcEmitMs;
            if (outcome.m_FastX64Ms > 0)
            {
                timings.m_Stages["fast_x64"] += outcome.m_FastX64Ms;
            }
            if (k_CheckSinksEnabled)
            {
                timings.m_Stages["sink_check"] += outcome.m_SinkCheckMs;
            }
            timings.m_Counters.m_FunctionsLowered += outcome.m_Counts.m_Functions;
            timings.m_Counters.m_IrInstructions += outcome.m_Counts.m_Instructions;
            if (!outcome.m_ParseError.empty())
            {
                k_Reject(outcome.m_ParseError, outcome.m_FaultedText);
                return {};
            }
            if (!outcome.m_VerifyError.empty())
            {
                auto text = LlvmIr(m_Program, m_Cgus, k_Cgu, k_OptionsFor(k_Cgu));
                if (!text.Ok())
                {
                    if (text.SummaryStale())
                    {
                        return std::unexpected(SummaryStale{});
                    }
                    if (text.HasDiagnostic() && text.m_Diagnostic)
                    {
                        const auto& d = *text.m_Diagnostic;
                        const Source& locSrc = d.m_Source ? *d.m_Source : source;
                        RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                        return {};
                    }
                    RecordFailure(source, Diagnostic{"E9000", text.m_Message, {0, 0}, source.Locate({0, 0})});
                    return {};
                }
                k_Reject("error: " + outcome.m_VerifyError, text.m_Text);
                return {};
            }
            if (!outcome.m_SinkMismatch.empty())
            {
                // A disagreement is a compiler bug whatever its class; a class the
                // audit already knows is named so it never reads as a new one.
                const auto k_Known = KnownSinkDifference(outcome.m_SinkMismatch);
                std::string message = "internal compiler error: IR sinks disagree: ";
                if (!k_Known.empty())
                {
                    message += "known " + k_Known + ": ";
                }
                message += outcome.m_SinkMismatch;
                message += "; please report";
                RecordFailure(source, Diagnostic{"E9000", std::move(message), {0, 0}, source.Locate({0, 0})});
                return {};
            }
            if (!outcome.m_EmitError.empty())
            {
                fatalScope.reset();
                crashGuard.reset();
                RecordFailure(source, Diagnostic{"E9001",
                                                 "LLVM object generation failed: " + outcome.m_EmitError,
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return {};
            }
            if (!outcome.m_Ran)
            {
                // Unreachable: a CGU is skipped only above a failed one, reported
                // above.
                RecordFailure(source, Diagnostic{"E9000",
                                                 "internal compiler error: CGU " + std::to_string(k_Cgu) +
                                                     " was not built; please report",
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return {};
            }
            m_Artifacts.m_Digests[k_Cgu] = outcome.m_Digest;
            m_Artifacts.m_Sizes[k_Cgu] = outcome.m_Size;
            m_Artifacts.m_Objects[k_Cgu] = m_Staging / ObjectName(k_Cgu);
            ++timings.m_Counters.m_CgusBuilt;
            if (outcome.m_FastUsed)
            {
                ++timings.m_Counters.m_FastCgus;
            }
            else
            {
                ++timings.m_Counters.m_LlvmCgus;
            }
            if (k_Copying)
            {
                // What this lowering referenced, answered against this program state.
                const auto& callees = m_Artifacts.m_Callees[k_Cgu].emplace(outcome.m_Counts.m_CrossUnitCallees);
                const std::size_t k_CguUnit = (m_Cgus.m_Cgus[k_Cgu].m_WholeProgram || m_Cgus.m_Cgus[k_Cgu].m_Instances)
                                                  ? SIZE_MAX
                                                  : m_Cgus.m_Cgus[k_Cgu].m_Unit;
                m_Artifacts.m_Keys[k_Cgu] = CopyKey(m_Secret, m_Artifacts.m_BaseKeys[k_Cgu], m_Program, m_Cgus, callees,
                                                    m_UnitInput, k_CguUnit);
            }
        }
        if (fileRequest.m_ExplainCache)
        {
            const Progress::Hold k_Quiet;
            std::cerr << "[cache] codegen backend=" << m_FilePlan.m_BackendKey
                      << " fast_cgus=" << timings.m_Counters.m_FastCgus
                      << " llvm_cgus=" << timings.m_Counters.m_LlvmCgus
                      << " llvm_loaded=" << (NativeTools::IsLlvmMapped() ? "1" : "0") << '\n';
            for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
            {
                if (!outcomes[k_Cgu].m_FastFallbackReason.empty())
                {
                    std::cerr << "[cache] cgu " << k_Cgu
                              << " fast_x64 fallback -> llvm: " << outcomes[k_Cgu].m_FastFallbackReason << '\n';
                }
            }
        }
    }
    fatalScope.reset();
    crashGuard.reset();
    return {};
}
} // namespace Agni
