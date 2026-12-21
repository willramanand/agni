#include "driver/FileAttempt.hpp"

#include <filesystem>
#include <iostream>
#include <optional>
#include <system_error>

#include "diagnostic_render.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/Information.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"
#include "support/StageTimer.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
// Only the current attempt contributes to its stage map, including any
// nested loader/checker scopes. Restore the previous binding on every exit.
class ActiveStages
{
public:
    explicit ActiveStages(StageMap& stages) : k_Previous(active_stages)
    {
        active_stages = &stages;
    }
    ActiveStages(const ActiveStages&) = delete;
    auto operator=(const ActiveStages&) -> ActiveStages& = delete;
    ~ActiveStages()
    {
        active_stages = k_Previous;
    }

private:
    StageMap* const k_Previous;
};
} // namespace

FileSession::FileSession(int argc, char** argv, const FileExporter& exporter) : m_FileRequest(argc, argv, exporter)
{
    m_Timings.adopt_driver_origin();
}

auto FileSession::Prepare(int argc, char** argv) -> bool
{
    if (!m_FileRequest.ParseOptions(argc, argv, m_Source))
    {
        return false;
    }
    if (HandleInformationRequest(m_FileRequest, m_Source))
    {
        return false;
    }
    SetProcessPriority(ResolveProcessPriority(m_FileRequest.m_PriorityFlag));
    if (!m_FileRequest.ValidateCompilation(m_Source))
    {
        return false;
    }
    // Under the project driver (stderr captured) the driver decides:
    // AGNI_PROGRESS=always plus AGNI_INTERNAL_PROGRESS_CONSOLE=1 = draw on the
    // terminal itself. Test-only: =stderr = draw the terminal line on stderr
    // anyway, at every stage start.
    if (const auto k_Mode = progress::resolve(m_FileRequest.m_ProgressFlag, m_FileRequest.m_Json))
    {
        const auto k_ConsoleEnv = TryEnvironmentValue("AGNI_INTERNAL_PROGRESS_CONSOLE");
        const auto k_ConsoleValue = k_ConsoleEnv ? *k_ConsoleEnv : std::optional<std::string>{};
        const bool k_Plain = *k_Mode == progress::Mode::plain;
        const bool k_Console = k_Plain && k_ConsoleValue.value_or("") == "1";
        const bool k_OnStderr = k_Plain && k_ConsoleValue.value_or("") == "stderr";
        progress::draw_at_begin(k_OnStderr);
        progress::start(k_Console || k_OnStderr ? progress::Mode::tty : *k_Mode, k_Console);
    }
    set_diagnostic_color(resolve_color(m_FileRequest.m_ColorFlag, m_FileRequest.m_Json));
    set_diagnostic_style(
        resolve_diagnostic_style(m_FileRequest.m_DiagnosticStyleFlag, m_FileRequest.m_ColorFlag, m_FileRequest.m_Json));
    std::error_code inputEc;
    const auto k_AbsInput = Fs::absolute(m_FileRequest.m_Input, inputEc);
    m_Source.m_Path = (inputEc ? m_FileRequest.m_Input : k_AbsInput).lexically_normal().string();

    return true;
}

void FileSession::RecordFailure()
{
    if (!m_Active.empty())
    {
        m_Checks[m_Active] = !m_Source.m_Diagnostics.empty() && (m_Source.m_Diagnostics.back().m_Code == "E0901" ||
                                                                 m_Source.m_Diagnostics.back().m_Code == "E0902")
                                 ? "unsupported"
                                 : "failed";
    }
}
auto FileSession::ReportFailure() const -> int
{
    progress::stop();
    m_Source.Report(m_FileRequest.m_Json, m_Checks,
                    m_FileRequest.m_Command == "check" || m_FileRequest.m_Command == "capabilities"
                        ? m_FileRequest.m_Command
                        : "build",
                    m_FileRequest.m_Target, std::cout, std::cerr, false, m_FileRequest.m_Version);
    return 1;
}

auto RunFileAttempt(int argc, char** argv, const FileExporter& exporter, FileAttempt attempt, bool* summaryStale) -> int
{
    if (summaryStale)
    {
        *summaryStale = false;
    }
    FileSession session(argc, argv, exporter);
    const ActiveStages k_Stages(session.m_Timings.stages);
    const progress::Session k_ProgressSession;
    ClearThreadBail();
    if (!session.Prepare(argc, argv))
    {
        if (HasThreadBail() || !session.m_Source.m_Diagnostics.empty())
        {
            ClearThreadBail();
            session.RecordFailure();
            return session.ReportFailure();
        }
        return 0;
    }
    auto result = session.Execute(attempt);
    if (!result)
    {
        ClearThreadBail();
        if (summaryStale)
        {
            *summaryStale = true;
            return 0;
        }
        session.m_Source.m_Diagnostics.push_back({"E9000", "stale module summary", {0, 0}, std::nullopt});
        if (!session.m_Active.empty())
        {
            session.m_Checks[session.m_Active] = "failed";
        }
        return session.ReportFailure();
    }
    if (HasThreadBail() || !session.m_Source.m_Diagnostics.empty())
    {
        ClearThreadBail();
        session.RecordFailure();
        return session.ReportFailure();
    }
    return *result;
}
} // namespace Agni
