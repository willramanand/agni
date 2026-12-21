#include "driver/NoopProbe.hpp"

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "backend/IrFailure.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "verify_incremental.hpp"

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
    const bool k_InputFastPath =
        !k_NoopChecked && !fileRequest.m_NoIncremental && fileRequest.m_Command != "check" && !fileRequest.m_EmitLlvm &&
        !fileRequest.m_EmitObj && fileRequest.m_LayoutPath.empty() && fileRequest.m_PanicGate.m_Entries.empty() &&
        fileRequest.m_PanicGate.m_AllowlistPath.empty() && fault == IrFault::None && noop_allowed(request);
    std::string noopExplain;
    m_Hit = k_InputFastPath ? check_noop(request, timings, m_SecretValue, m_EntryRead,
                                         fileRequest.m_ExplainCache ? &noopExplain : nullptr)
                            : std::nullopt;
    if (fileRequest.m_ExplainCache && !noopExplain.empty())
    {
        const progress::Hold k_Quiet;
        std::cerr << noopExplain;
    }
    else if (fileRequest.m_ExplainCache && !k_InputFastPath && !k_NoopChecked &&
             (fileRequest.m_Command == "build" || fileRequest.m_Command == "run"))
    {
        const progress::Hold k_Quiet;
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
        if (auto wr =
                TryWriteWholeFile(fileRequest.m_TimingsPath, session.m_Timings.json(native_tools::IsLlvmMapped()));
            !wr)
        {
            RecordFailure(session.m_Source, Diagnostic{"E9000", wr.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
    }
    if (auto dep = WriteDepfile(fileRequest, hit.output.string(), hit.dep_inputs); !dep)
    {
        RecordFailure(session.m_Source, Diagnostic{"E9000", dep.error(), {0, 0}, session.m_Source.Locate({0, 0})});
        return 1;
    }
    if (const auto k_RecordEnv = TryEnvironmentValue("AGNI_INTERNAL_BUILD_RECORD");
        k_RecordEnv && *k_RecordEnv && !(*k_RecordEnv)->empty())
    {
        const auto& record = *k_RecordEnv;
        std::error_code ec;
        const auto k_Abs = Fs::absolute(hit.output, ec);
        if (auto wr = TryWriteWholeFile(*record, build_record_header(ec ? hit.output : k_Abs, true)); !wr)
        {
            RecordFailure(session.m_Source, Diagnostic{"E9000", wr.error(), {0, 0}, session.m_Source.Locate({0, 0})});
            return 1;
        }
    }
    if (fileRequest.m_StrictBuild)
    {
        progress::stop();
        session.m_Source.Report(fileRequest.m_Json, session.m_Checks, "build", fileRequest.m_Target, std::cout,
                                std::cerr, false, fileRequest.m_Version);
        return 0;
    }
    const auto [k_Out, k_Err] =
        noop_hit_report(request, fileRequest.m_Json, fileRequest.m_Target, hit.output, fileRequest.m_Version);
    std::cout << k_Out;
    std::cerr << k_Err;
    if (fileRequest.m_Command == "run")
    {
        const auto k_RunRes = TryRunProcess({hit.output.string()});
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
