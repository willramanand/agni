#include "driver/ObjectBuild.hpp"

#include <llvm-c/Analysis.h>

#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/PartitionPlan.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

auto EmitObjects(FileSession& session, const FilePlan& filePlan, Program& program, const BodySummaries* summaries)
    -> std::expected<int, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    // H7.0b (D919): `build --emit-obj` lowers and emits every CGU for the
    // selected profile into the `output` directory as `cgu-<i>.o` (COFF / ELF /
    // Mach-O per the triple) and stops: no store, no runtime object, no link, no
    // no-op manifest. The objects reference the runtime (`agni_panic` ..)
    // undefined; linking them is the caller's (H8 owns cross links). Sequential,
    // one LLVM context per CGU.
    const auto k_Fail = [&](std::string code, std::string message) -> int
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return 1;
    };
    session.m_Active = "code_generation";
    const Lowering::ErrorTraceScope k_ErrorTraceScope(fileRequest.m_ErrorTraces);
    auto plannedCgus = TryPlanPartition(program, fileRequest.m_OptLevel, ReachabilityOptions{});
    if (!plannedCgus)
    {
        if (plannedCgus.error().m_Kind == ReachabilityError::Kind::SummaryStale)
        {
            return std::unexpected(SummaryStale{});
        }
        return k_Fail("E9000", plannedCgus.error().m_Message);
    }
    if (!source.m_Diagnostics.empty())
    {
        return 1;
    }
    const auto k_Cgus = std::move(*plannedCgus);
    const auto k_ParseOptToggle = [](const char* name) -> std::optional<bool>
    {
        const auto k_Env = TryEnvironmentValue(name);
        if (!k_Env || !*k_Env || (*k_Env)->empty())
        {
            return std::nullopt;
        }
        std::string lower = **k_Env;
        for (char& ch : lower)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lower == "on" || lower == "1" || lower == "true")
        {
            return true;
        }
        if (lower == "off" || lower == "0" || lower == "false")
        {
            return false;
        }
        return std::nullopt;
    };
    const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_OPT_TRACE");
    const bool k_OptTrace = k_TraceEnv && *k_TraceEnv && (**k_TraceEnv == "1" || **k_TraceEnv == "true");
    const bool k_HotReload = filePlan.m_HotReload || fileRequest.m_HotReload || fileRequest.HasEmitKind("dylib");
    LoweringOptions::Debug effectiveDebug = fileRequest.m_DebugLevel;
    if (fileRequest.m_Coverage && effectiveDebug == LoweringOptions::Debug::None)
    {
        effectiveDebug = LoweringOptions::Debug::Lines;
    }
    const LoweringOptions k_LoweringOptions{
        .m_Remap = fileRequest.m_Remap,
        .m_FuzzTarget = std::string(),
        .m_TestFilter = {},
        .m_AbiSymbol = {},
        .m_Debug = effectiveDebug,
        .m_TraceResources = fileRequest.m_TraceResources,
        .m_TypeFault = false,
        .m_WidthFault = false,
        .m_VerifyFault = false,
        .m_FatalFault = false,
        .m_AddressSanitizer = false,
        .m_ThreadSanitizer = false,
        .m_UnsafeChecks = filePlan.m_UnsafeChecks,
        .m_Test = false,
        .m_Bench = false,
        .m_DllExport = k_HotReload && std::string_view(filePlan.m_Selected->m_Os) == "windows",
        .m_Optimize = filePlan.m_Optimize,
        .m_OptTrace = k_OptTrace,
        .m_UseCpuDetectCall = fileRequest.m_OptLevel <= 1 && std::string_view(filePlan.m_Selected->m_Os) == "windows",
        .m_Coverage = fileRequest.m_Coverage,
        .m_HotReload = k_HotReload,
        .m_OptBounds = k_ParseOptToggle("AGNI_INTERNAL_OPT_BOUNDS"),
        .m_OptAggregate = k_ParseOptToggle("AGNI_INTERNAL_OPT_AGGREGATE"),
        .m_OptInduction = k_ParseOptToggle("AGNI_INTERNAL_OPT_INDUCTION"),
        .m_OptRangeProof = k_ParseOptToggle("AGNI_INTERNAL_OPT_RANGE_PROOF"),
        .m_OptAttrs = k_ParseOptToggle("AGNI_INTERNAL_OPT_ATTRS"),
        .m_OptAsync = k_ParseOptToggle("AGNI_INTERNAL_OPT_ASYNC")};
    std::error_code dirEc;
    Fs::create_directories(fileRequest.m_Output, dirEc);
    if (dirEc)
    {
        return k_Fail("E9000",
                      "cannot create output directory " + fileRequest.m_Output.string() + ": " + dirEc.message());
    }
    SettleLoweringMemos(program);
    const bool k_AllowFastObj = filePlan.m_BackendKey == "fast" && !fileRequest.m_Coverage && !k_HotReload;
    // Same backend choice as the linking build, which sends every CGU through
    // LLVM under the sink check: the emitted objects stay byte-identical to the
    // stored ones.
    const auto k_SinkCheckEnv = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
    const bool k_CheckSinksObj = k_SinkCheckEnv && *k_SinkCheckEnv == std::optional<std::string>("1");
    std::optional<LlvmFatalScope> emitObjFatal;
    bool llvmReady = false;
    const auto k_EnsureLlvmReady = [&]() -> bool
    {
        if (llvmReady)
        {
            return true;
        }
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            RecordFailure(source, Diagnostic{"E9000", k_ApiRes.error(), {0, 0}, source.Locate({0, 0})});
            return false;
        }
        emitObjFatal.emplace(**k_ApiRes);
        if (!InitializeLlvmTarget(filePlan.m_Triple))
        {
            RecordFailure(source, Diagnostic{"E9001",
                                             "LLVM object generation failed: no LLVM target "
                                             "for " +
                                                 std::string(filePlan.m_Triple),
                                             {0, 0},
                                             source.Locate({0, 0})});
            return false;
        }
        llvmReady = true;
        return true;
    };
    const Progress::Scope k_CodegenStage(Progress::Stage::Codegen, k_Cgus.m_Cgus.size());
    for (std::size_t cgu = 0; cgu < k_Cgus.m_Cgus.size(); ++cgu)
    {
        const Progress::Step k_Step(nullptr);
        if (k_AllowFastObj && FastX64Eligible(*filePlan.m_Selected, fileRequest.m_OptLevel, k_LoweringOptions,
                                              k_Cgus.m_Cgus[cgu], false, filePlan.m_ThinLto, k_CheckSinksObj))
        {
            auto fast = EmitCguFastX64(program, k_Cgus, cgu, k_LoweringOptions);
            if (!fast.m_Supported && fast.m_Failure != Lowering::LowerFailureKind::None)
            {
                if (fast.m_Failure == Lowering::LowerFailureKind::SummaryStale)
                {
                    return std::unexpected(SummaryStale{});
                }
                if (fast.m_Failure == Lowering::LowerFailureKind::Diagnostic && fast.m_Diagnostic)
                {
                    const auto& d = *fast.m_Diagnostic;
                    const Source& locSrc = d.m_Source ? *d.m_Source : source;
                    RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                    return 1;
                }
                return k_Fail("E9000", fast.m_FallbackReason);
            }
            if (fast.m_Supported)
            {
                if (auto wr =
                        TryWriteWholeFile(fileRequest.m_Output / ("cgu-" + std::to_string(cgu) + ".o"), fast.m_Object);
                    !wr)
                {
                    return k_Fail("E9000", wr.error());
                }
                timings.m_Counters.m_FunctionsLowered += fast.m_Counts.m_Functions;
                timings.m_Counters.m_IrInstructions += fast.m_Counts.m_Instructions;
                ++timings.m_Counters.m_CgusBuilt;
                ++timings.m_Counters.m_FastCgus;
                continue;
            }
        }
        if (!k_EnsureLlvmReady())
        {
            return 1;
        }
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            return k_Fail("E9000", k_ApiRes.error());
        }
        LlvmModule built(**k_ApiRes);
        Lowering::LowerFailureKind failure = Lowering::LowerFailureKind::None;
        Lowering::LowerDiagnostic diag;
        auto lowered =
            LowerToLlvm(program, k_Cgus, cgu, k_LoweringOptions, built.m_Context, false, nullptr, &failure, &diag);
        if (!lowered)
        {
            if (failure == Lowering::LowerFailureKind::SummaryStale)
            {
                return std::unexpected(SummaryStale{});
            }
            if (failure == Lowering::LowerFailureKind::Diagnostic)
            {
                const Source& locSrc = diag.m_Source ? *diag.m_Source : source;
                RecordFailure(source, Diagnostic{diag.m_Code, diag.m_Message, diag.m_Span, locSrc.Locate(diag.m_Span)});
                return 1;
            }
            return k_Fail("E9000", lowered.error());
        }
        built.m_Module = *lowered;
        char* message = nullptr;
        if (built.m_Api.m_LlvmVerifyModule(built.m_Module, LLVMReturnStatusAction, &message))
        {
            return k_Fail("E9000", "internal compiler error: LLVM rejected the generated IR: " +
                                       TakeLlvmMessage(built.m_Api, message, "no diagnostic") + "; please report");
        }
        if (message)
        {
            built.m_Api.m_LlvmDisposeMessage(message);
        }
        const auto k_Emitted = EmitObject(built.m_Module,
                                          {filePlan.m_Triple,
                                           filePlan.m_Optimize,
                                           true,
                                           k_CheckSinksObj,
                                           false,
                                           false,
                                           false,
                                           LlvmTargetCpu(filePlan.m_Build),
                                           LlvmTargetFeatures(filePlan.m_Build),
                                           fileRequest.m_OptLevel,
                                           filePlan.m_ThinLto,
                                           false,
                                           false,
                                           false,
                                           false,
                                           false,
                                           PgoMode::Off,
                                           {},
                                           {},
                                           TargetCodeModel::Default,
                                           fileRequest.m_Coverage},
                                          DriverLlvmPool());
        if (!k_Emitted.m_Error.empty())
        {
            return k_Fail("E9001", "LLVM object generation failed: " + k_Emitted.m_Error);
        }
        if (auto wr =
                TryWriteWholeFile(fileRequest.m_Output / ("cgu-" + std::to_string(cgu) + ".o"), k_Emitted.m_Object);
            !wr)
        {
            return k_Fail("E9000", wr.error());
        }
        ++timings.m_Counters.m_CgusBuilt;
        ++timings.m_Counters.m_LlvmCgus;
    }
    session.m_Checks["code_generation"] = "passed";
    if (!fileRequest.m_TimingsPath.empty())
    {
        timings.m_Counters.m_InstanceVerdictHits = program.m_InstanceVerdictCheckerHits;
        timings.m_Counters.m_InstanceVerdictMisses = program.m_InstanceVerdictCheckerMisses;
        timings.m_Counters.m_SplitSurfaceCutoffs = summaries ? summaries->m_SplitSurfaceCutoffs : 0;
        timings.m_Counters.m_SplitSurfaceInvalidations = summaries ? summaries->m_SplitSurfaceInvalidations : 0;
        timings.m_Counters.m_SummaryViewEdges = program.m_SummaryViewEdges;
        const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
        if (auto wr = TryWriteWholeFile(fileRequest.m_TimingsPath, timings.Json(k_LlvmLoaded)); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
        if (auto wr = timings.WriteCompanionDetail(fileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
    }
    if (!fileRequest.m_EmitDepsPath.empty())
    {
        if (auto dep = WriteDepfile(fileRequest, fileRequest.m_Output.string(),
                                    CollectDependencies(fileRequest, program, session.m_Models != nullptr, {}));
            !dep)
        {
            return k_Fail("E9000", dep.error());
        }
    }
    Progress::Stop();
    source.Report(fileRequest.m_Json, session.m_Checks, "build", fileRequest.m_Target, std::cout, std::cerr, false,
                  fileRequest.m_Version);
    if (!fileRequest.m_Json)
    {
        std::cout << "Emitted " << k_Cgus.m_Cgus.size() << " object(s) to " << fileRequest.m_Output.string() << '\n';
    }
    return 0;
}
} // namespace Agni
