#include "cli/ProgramRun.hpp"
#include "cli/Runner.hpp"
#include "cli/TargetDoctor.hpp"

#include <chrono>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <signal.h>
#endif

#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/SymbolizeSupport.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;
namespace
{
#ifdef _WIN32
auto WINAPI IgnoreInterrupt(DWORD event) -> BOOL
{
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
#else
void IgnoreInterrupt(int)
{
}
#endif
// Ctrl-C in the console reaches both Agni and an inheriting child (libFuzzer):
// Agni keeps waiting while the child writes its final report, then returns the
// child's status. A handler, not SIG_IGN / a NULL console handler, so the child
// does not inherit the ignore.
class InterruptGuard
{
#ifndef _WIN32
    struct sigaction m_Previous{};
#endif

public:
    InterruptGuard()
    {
#ifdef _WIN32
        SetConsoleCtrlHandler(IgnoreInterrupt, TRUE);
#else
        struct sigaction action{};
        action.sa_handler = IgnoreInterrupt;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, &m_Previous);
#endif
    }
    InterruptGuard(const InterruptGuard&) = delete;
    auto operator=(const InterruptGuard&) -> InterruptGuard& = delete;
    ~InterruptGuard()
    {
#ifdef _WIN32
        SetConsoleCtrlHandler(IgnoreInterrupt, FALSE);
#else
        sigaction(SIGINT, &m_Previous, nullptr);
#endif
    }
};
} // namespace

auto ProgramRun::Execute(CompileResult& out) const -> std::expected<int, Project::Error>
{
    if (m_Command == "run" || m_Command == "test")
    {
        const auto k_PhaseStart = std::chrono::steady_clock::now();
        if (!m_Runner.empty() && m_Target != nullptr)
        {
            const auto k_Doctor = InspectTarget(*m_Target, m_TargetSdk, false);
            const Fs::path k_Sysroot =
                k_Doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : k_Doctor.m_Sdk.m_Path / k_Doctor.m_Sdk.m_Sysroot;
            const auto k_Exec = ResolveExecutionPlan(*m_Target, m_Runner, k_Sysroot);
            if (!k_Exec.Runnable())
            {
                return std::unexpected(Project::Error("PKG0901", k_Exec.m_Remedy));
            }
            const auto k_RunRes = ExecuteWithPlan(k_Exec, m_Destination, m_Arguments, 0, k_ProgramOutputLimit);
            Agni::ProcessOutput captured{};
            captured.m_Out = k_RunRes.m_Out;
            captured.m_Err = k_RunRes.m_Err;
            captured.m_ExitCode = k_RunRes.m_ExitCode;
            captured.m_Truncated = k_RunRes.m_Truncated;
            out.m_Program = std::move(captured);
            out.m_Phases.push_back({"execution", ElapsedMilliseconds(k_PhaseStart), std::nullopt});
            if (k_RunRes.m_Kind == RunOutcomeKind::MissingRunner || k_RunRes.m_Kind == RunOutcomeKind::Timeout)
            {
                return std::unexpected(Project::Error("PKG0002", k_RunRes.m_Detail));
            }
            out.m_ExitCode = out.m_Program->m_ExitCode;
            return out.m_ExitCode;
        }
        std::vector<std::string> run{m_Destination.string()};
        run.insert(run.end(), m_Arguments.begin(), m_Arguments.end());
        const bool k_InheritStdin = m_Command == "run";
        auto res = Agni::TryCaptureProcess(run, k_ProgramOutputLimit, false, 0, nullptr, nullptr, nullptr, nullptr,
                                           false, true, k_InheritStdin);
        if (!res)
        {
            return std::unexpected(Project::Error("PKG0002", res.error()));
        }
        out.m_Program = std::move(*res);
        out.m_Phases.push_back({"execution", ElapsedMilliseconds(k_PhaseStart), std::nullopt});
        // H1.6 (D85): a panic trace in stderr is symbolized against the exe just
        // run.
        if (out.m_Program->m_Err.find("agni-frame ") != std::string::npos)
        {
            std::string warning;
            out.m_Program->m_Err = SymbolizeLog(m_Destination, out.m_Program->m_Err, warning);
            if (!warning.empty())
            {
                out.m_Program->m_Err += std::string(Agni::k_ToolName) + ": warning: " + warning + "\n";
            }
        }
        out.m_ExitCode = out.m_Program->m_ExitCode;
        return out.m_ExitCode;
    }
    if (m_Command == "fuzz")
    {
        // Slice 5e (D518): libFuzzer keeps its corpus in target/fuzz/<M.F>/corpus
        // and writes findings (crash-<sha1>) to target/fuzz/<M.F>/artifacts/; a
        // finding is a non-zero exit. The user's `-- args` follow ours (libFuzzer:
        // last flag wins).
        const auto k_Base = m_Root / "target" / "fuzz" / m_FuzzDirectory;
        const auto k_Inside = Fs::path("target") / "fuzz" / m_FuzzDirectory;
        if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, k_Inside, "fuzz directory"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
        std::error_code ec;
        Fs::create_directories(k_Base / "corpus", ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot create fuzz corpus directory: " + ec.message()));
        }
        Fs::create_directories(k_Base / "artifacts", ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot create fuzz artifact directory: " + ec.message()));
        }
        if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, k_Inside / "corpus", "fuzz corpus directory"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
        if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, k_Inside / "artifacts", "fuzz artifact directory"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
        std::vector<std::string> run{m_Destination.string(),
                                     "-artifact_prefix=" + ((k_Base / "artifacts").string() + "/")};
        run.insert(run.end(), m_Arguments.begin(), m_Arguments.end());
        run.push_back((k_Base / "corpus").string());
        const std::vector<std::string> k_FuzzUnsetEnv{"AGNI_REGISTRY_TOKEN"};
        const auto k_PhaseStart = std::chrono::steady_clock::now();
        if (m_Json)
        {
#ifndef _WIN32
            // On POSIX, CaptureImpl shares the parent's process group so terminal
            // SIGINT reaches both parent and child; wait for the fuzzer to emit
            // its final report and return one well-formed JSON result. On Windows,
            // CaptureImpl uses CREATE_NO_WINDOW so parent Ctrl-C does not reach the child.
            const InterruptGuard k_Interrupt;
#endif
            // The envelope carries the output; keep its tail (the final crash
            // report).
            auto res = Agni::TryCaptureProcess(run, k_ProgramOutputLimit, true, 0, nullptr, &k_FuzzUnsetEnv, nullptr,
                                               nullptr, false, true);
            if (!res)
            {
                return std::unexpected(Project::Error("PKG0002", res.error()));
            }
            out.m_Program = std::move(*res);
            out.m_Phases.push_back({"execution", ElapsedMilliseconds(k_PhaseStart), std::nullopt});
            out.m_ExitCode = out.m_Program->m_ExitCode;
            return out.m_ExitCode;
        }
        // Text: the fuzzer inherits stdout / stderr, so its progress shows live and
        // Ctrl-C loses nothing. The build output prints first, then is not
        // re-emitted.
        if (out.m_Compiler)
        {
            Relay(std::cout, out.m_Compiler->m_Out);
            Relay(std::cerr, out.m_Compiler->m_Err);
            out.m_Compiler.reset();
        }
        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);
        const InterruptGuard k_Interrupt;
        const auto k_CodeRes = Agni::TryRunProcess(run, 0, false, &k_FuzzUnsetEnv);
        if (!k_CodeRes)
        {
            return std::unexpected(Project::Error("PKG0002", k_CodeRes.error()));
        }
        const int k_Code = *k_CodeRes;
        out.m_Phases.push_back({"execution", ElapsedMilliseconds(k_PhaseStart), std::nullopt});
        out.m_ExitCode = k_Code;
        return k_Code;
    }
    out.m_ExitCode = 0;
    return 0;
}
} // namespace Agni::Cli
