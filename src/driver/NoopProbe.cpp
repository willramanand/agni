#include "driver/NoopProbe.hpp"

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "backend/IrFailure.hpp"
#include "cli/Runner.hpp"
#include "cli/TargetDoctor.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "VerifyIncremental.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

NoopProbe::NoopProbe(const FileRequest& fileRequest, const NoopRequest& request, Timings& timings, IrFault fault)
{
    // P2 b1: `agni build` ran this same check in its own process to a miss just
    // before starting the compiler. Clear the flag so children do not inherit it.
    const auto k_NoopCheckedEnv = TryEnvironmentValue("AGNI_INTERNAL_NOOP_CHECKED");
    const bool k_NoopChecked = k_NoopCheckedEnv && *k_NoopCheckedEnv == std::optional<std::string>("miss");
    if (k_NoopChecked)
    {
        (void)ProcessVariable("AGNI_INTERNAL_NOOP_CHECKED").Apply();
    }
    const bool k_IsCheck = fileRequest.m_Command == "check";
    timings.RecordReason("check_eligibility", k_IsCheck ? "check_command" : "non_check");
    const bool k_InputFastPath =
        !k_NoopChecked && !fileRequest.m_NoIncremental && !k_IsCheck && !fileRequest.m_EmitLlvm &&
        !fileRequest.m_EmitObj && !fileRequest.WantsOptInspection() && fileRequest.m_LayoutPath.empty() &&
        fileRequest.m_PanicGate.m_Entries.empty() && fileRequest.m_PanicGate.m_AllowlistPath.empty() &&
        fault == IrFault::None && NoopAllowed(request);
    std::string noopExplain;
    m_Hit = k_InputFastPath ? CheckNoop(request, timings, m_SecretValue, m_EntryRead,
                                        fileRequest.m_ExplainCache ? &noopExplain : nullptr)
                            : std::nullopt;
    if (k_InputFastPath)
    {
        timings.RecordReason("noop_outcome", m_Hit ? "hit" : "miss");
    }
    else if (k_NoopChecked)
    {
        timings.RecordReason("noop_outcome", "skipped_already_checked");
    }
    else if (k_IsCheck)
    {
        timings.RecordReason("noop_outcome", "skipped_check");
    }
    else if (fileRequest.m_NoIncremental || IncrementalDisabledByEnvironment())
    {
        timings.RecordReason("noop_outcome", "skipped_no_incremental");
    }
    else
    {
        timings.RecordReason("noop_outcome", "skipped_options");
    }
    if (fileRequest.m_ExplainCache && !noopExplain.empty())
    {
        const Progress::Hold k_Quiet;
        std::cerr << noopExplain;
    }
    else if (fileRequest.m_ExplainCache && !k_InputFastPath && !k_NoopChecked &&
             (fileRequest.m_Command == "build" || fileRequest.m_Command == "run"))
    {
        const Progress::Hold k_Quiet;
        std::cerr << (fileRequest.m_NoIncremental ? "[cache] noop skipped: --no-incremental\n"
                                                  : "[cache] noop skipped: fast path disabled by build "
                                                    "options or "
                                                    "environment\n");
    }
}

auto ReuseOutput(FileSession& session, const NoopRequest& request, const NoopHit& hit) -> int
{
    const auto& fileRequest = session.m_FileRequest;
    // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never
    // loaded); every check passed when the manifest was written and its inputs
    // are equal.
    if (!fileRequest.m_TimingsPath.empty())
    {
        const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
        if (auto wr = TryWriteWholeFile(fileRequest.m_TimingsPath, session.m_Timings.Json(k_LlvmLoaded)); !wr)
        {
            RecordFailure(session.m_Source, Diagnostic{"E9000", wr.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
        if (auto wr = session.m_Timings.WriteCompanionDetail(fileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
        {
            RecordFailure(session.m_Source, Diagnostic{"E9000", wr.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
    }
    if (auto dep = WriteDepfile(fileRequest, hit.m_Output.string(), hit.m_DepInputs); !dep)
    {
        RecordFailure(session.m_Source, Diagnostic{"E9000", dep.error(), {0, 0}, session.m_Source.Locate({0, 0})});
        return 1;
    }
    if (const auto k_RecordEnv = TryEnvironmentValue("AGNI_INTERNAL_BUILD_RECORD");
        k_RecordEnv && *k_RecordEnv && !(*k_RecordEnv)->empty())
    {
        const auto& record = *k_RecordEnv;
        std::error_code ec;
        const auto k_Abs = Fs::absolute(hit.m_Output, ec);
        if (auto wr = TryWriteWholeFile(*record, BuildRecordHeader(ec ? hit.m_Output : k_Abs, true)); !wr)
        {
            RecordFailure(session.m_Source, Diagnostic{"E9000", wr.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
    }
    if (fileRequest.m_StrictBuild)
    {
        Progress::Stop();
        session.m_Source.Report(fileRequest.m_Json, session.m_Checks, "build", fileRequest.m_Target, std::cout,
                                std::cerr, false, fileRequest.m_Version);
        return 0;
    }
    const auto [k_Out, k_Err] =
        NoopHitReport(request, fileRequest.m_Json, fileRequest.m_Target, hit.m_Output, fileRequest.m_Version);
    std::cout << k_Out;
    std::cerr << k_Err;
    if (fileRequest.m_Command == "run")
    {
        if (!fileRequest.m_Runner.empty() && request.m_Target != nullptr)
        {
            const auto k_Doctor = Cli::InspectTarget(*request.m_Target, fileRequest.m_TargetSdk, false, false);
            const Fs::path k_Sysroot =
                k_Doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : k_Doctor.m_Sdk.m_Path / k_Doctor.m_Sdk.m_Sysroot;
            const auto k_Exec = Cli::ResolveExecutionPlan(*request.m_Target, fileRequest.m_Runner, k_Sysroot);
            if (!k_Exec.Runnable())
            {
                RecordFailure(session.m_Source,
                              Diagnostic{"E0901", k_Exec.m_Remedy, {0, 0}, session.m_Source.Locate({0, 0})});
                return 1;
            }
            const auto k_Run = Cli::ExecuteWithPlan(k_Exec, hit.m_Output, {}, 0, SIZE_MAX);
            std::cout.write(k_Run.m_Out.data(), static_cast<std::streamsize>(k_Run.m_Out.size()));
            std::cerr.write(k_Run.m_Err.data(), static_cast<std::streamsize>(k_Run.m_Err.size()));
            std::cout.flush();
            std::cerr.flush();
            if (k_Run.m_Kind == Cli::RunOutcomeKind::MissingRunner || k_Run.m_Kind == Cli::RunOutcomeKind::Timeout)
            {
                RecordFailure(session.m_Source,
                              Diagnostic{"E9000", k_Run.m_Detail, {0, 0}, session.m_Source.Locate({0, 0})});
                return 1;
            }
            return k_Run.m_ExitCode;
        }
        const auto k_RunRes = TryRunProcess({hit.m_Output.string()});
        if (!k_RunRes)
        {
            RecordFailure(session.m_Source,
                          Diagnostic{"E9000", k_RunRes.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
        return *k_RunRes;
    }
    return 0;
}
} // namespace Agni
