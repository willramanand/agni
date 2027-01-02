#include "cli/CompilerTransport.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cli/ProjectReport.hpp"
#include "CompilerIdentity.hpp"
#include "Daemon.hpp"
#include "driver/IdentityRecord.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace
{
auto ParseCompilerMilliseconds(std::string_view jsonText) -> std::unordered_map<std::string, double>
{
    std::unordered_map<std::string, double> stages;
    const size_t k_KeyPos = jsonText.find("\"milliseconds\"");
    if (k_KeyPos == std::string_view::npos)
    {
        return stages;
    }
    const size_t k_Open = jsonText.find('{', k_KeyPos + 14);
    if (k_Open == std::string_view::npos)
    {
        return stages;
    }
    const size_t k_Close = jsonText.find('}', k_Open + 1);
    if (k_Close == std::string_view::npos)
    {
        return stages;
    }
    size_t pos = k_Open + 1;
    while (pos < k_Close)
    {
        const size_t k_Q1 = jsonText.find('"', pos);
        if (k_Q1 == std::string_view::npos || k_Q1 >= k_Close)
        {
            break;
        }
        const size_t k_Q2 = jsonText.find('"', k_Q1 + 1);
        if (k_Q2 == std::string_view::npos || k_Q2 >= k_Close)
        {
            break;
        }
        const std::string k_Name(jsonText.substr(k_Q1 + 1, k_Q2 - k_Q1 - 1));
        const size_t k_Colon = jsonText.find(':', k_Q2 + 1);
        if (k_Colon == std::string_view::npos || k_Colon >= k_Close)
        {
            break;
        }
        size_t valStart = k_Colon + 1;
        while (valStart < k_Close && (jsonText[valStart] == ' ' || jsonText[valStart] == '\t'))
        {
            ++valStart;
        }
        size_t valEnd = valStart;
        while (valEnd < k_Close && jsonText[valEnd] != ',' && jsonText[valEnd] != ' ' && jsonText[valEnd] != '\t' &&
               jsonText[valEnd] != '\r' && jsonText[valEnd] != '\n')
        {
            ++valEnd;
        }
        if (valEnd > valStart)
        {
            const std::string k_Num(jsonText.substr(valStart, valEnd - valStart));
            char* endPtr = nullptr;
            const double k_Val = std::strtod(k_Num.c_str(), &endPtr);
            if (endPtr != k_Num.c_str())
            {
                stages[k_Name] = k_Val;
            }
        }
        pos = valEnd + 1;
    }
    return stages;
}

void AppendCompilerPhaseBreakdown(const std::filesystem::path& timingsFile, bool checking,
                                  std::vector<ProjectPhase>& phases)
{
    const auto k_Text = Agni::TryReadWholeFile(timingsFile);
    if (!k_Text)
    {
        return;
    }
    const auto k_Stages = ParseCompilerMilliseconds(*k_Text);
    if (k_Stages.empty())
    {
        return;
    }
    const auto k_Sum = [&](std::initializer_list<const char*> keys) -> double
    {
        double total = 0.0;
        for (const char* key : keys)
        {
            if (const auto k_It = k_Stages.find(key); k_It != k_Stages.end())
            {
                total += k_It->second;
            }
        }
        return total;
    };
    const double k_Frontend = k_Sum({"read", "lex", "parse", "load_modules", "resolve_and_typecheck", "reference_loans",
                                     "post_borrow_surfaces", "post_borrow_verify", "async_transform", "lint"});
    const double k_Cache = k_Sum({"snapshots_load", "std_snapshot_write", "pkg_snapshot_write", "summary_read",
                                  "fn_reuse_plan", "checked_actions", "summary_verify", "load_reachability",
                                  "unit_inputs", "artifact_validation", "publish_objects", "metadata"});
    phases.push_back({"compiler.frontend", k_Frontend, std::nullopt});
    phases.push_back({"compiler.cache", k_Cache, std::nullopt});
    if (checking)
    {
        return;
    }
    const double k_Partition = k_Sum({"partition", "lowering_setup", "link_demands"});
    const double k_LlvmIr = k_Sum({"llvm_ir"});
    const double k_Optimizer = k_Sum({"llvm_passes"});
    const double k_Objects = k_Sum({"llvm_mc_emit", "fast_x64"});
    const double k_Link =
        k_Sum({"link_prepare", "link", "std_bundle", "dev_deps", "runtime_stage", "publish", "exe_record"});
    phases.push_back({"compiler.partition", k_Partition, std::nullopt});
    phases.push_back({"compiler.llvm_ir", k_LlvmIr, std::nullopt});
    phases.push_back({"compiler.optimizer", k_Optimizer, std::nullopt});
    phases.push_back({"compiler.objects", k_Objects, std::nullopt});
    phases.push_back({"compiler.link", k_Link, std::nullopt});
}
} // namespace
auto CompilerTransport::Execute(CompilerCommand request, CompileResult& out) const
    -> std::expected<void, Project::Error>
{
    auto& command = request.m_Arguments;
    // Re-read per invocation. A project can run multiple builds, and
    // even a replacement with identical metadata invalidates both shortcuts.
    const bool k_CompilerMatchesToolchain = Agni::CompilerHasIdentity(m_Compiler, Agni::k_CompilerBuildId);
    if (!k_CompilerMatchesToolchain)
    {
        command.emplace_back("--no-daemon");
        request.m_NoopMissed = false;
        request.m_CheckCacheMissed = false;
        request.m_NoopExplain.clear();
    }
    else if (m_DaemonFlag)
    {
        command.emplace_back(*m_DaemonFlag ? "--daemon" : "--no-daemon");
    }
    if (!request.m_Checking)
    {
        command.insert(command.end(), {"-o", Agni::PathToUtf8(request.m_Destination)});
    }
    const auto k_PhaseStart = std::chrono::steady_clock::now();
    // P2 a0: the timings report's clock starts at this driver's start; the
    // compiler records the driver's work so far as stage `driver` (the spawn
    // lands in untimed_ms).
    std::vector<std::pair<std::string, std::string>> origin;
    if (request.m_Timings)
    {
        origin.emplace_back("AGNI_INTERNAL_TIMINGS_ORIGIN", Agni::Timings::DriverOrigin(m_Started));
    }
    // P2 b1: the no-op check above ran to a miss on these inputs; the compiler
    // skips its own copy of it (a wrong hint only costs a rebuild, never a stale
    // hit).
    if (request.m_NoopMissed)
    {
        origin.emplace_back("AGNI_INTERNAL_NOOP_CHECKED", "miss");
    }
    if (request.m_CheckCacheMissed)
    {
        origin.emplace_back("AGNI_INTERNAL_CHECK_CACHE_CHECKED", "miss");
    }
    if (const auto k_TraceSnap = Agni::TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
        k_TraceSnap && *k_TraceSnap && !(*k_TraceSnap)->empty())
    {
        origin.emplace_back("AGNI_INTERNAL_TRACE_PKG_SNAP", **k_TraceSnap);
    }
    if (request.m_SuppressTtyProgress)
    {
        origin.emplace_back("AGNI_PROGRESS", "never");
        origin.emplace_back("AGNI_INTERNAL_PROGRESS_CONSOLE", "");
    }
    else
    {
        origin.insert(origin.end(), m_ProgressEnvironment.begin(), m_ProgressEnvironment.end());
    }
    origin.insert(origin.end(), m_DiagEnvironment.begin(), m_DiagEnvironment.end());
    std::optional<Agni::Progress::Hold> compilerDraws;
    if (!request.m_SuppressTtyProgress)
    {
        compilerDraws.emplace(); // the compiler owns the progress line meanwhile
    }
    if (m_Verbose)
    {
        const std::lock_guard<std::mutex> k_Lock(m_VerboseMu);
        const Agni::Progress::Hold k_QuietProgress;
        std::cerr << '[' << Agni::k_ToolName << "] running:";
        for (const auto& part : command)
        {
            std::cerr << ' ' << part;
        }
        std::cerr << '\n';
    }
    // Phase 6B: the project driver can send requests directly to the daemon.
    const bool k_WantDaemon = m_DaemonFlag.value_or(Agni::DaemonEnvEnabled().value_or(false));
    const bool k_TryDirectDaemon = k_WantDaemon && k_CompilerMatchesToolchain && !Agni::DaemonShouldBypass(command);
    bool usedDirectDaemon = false;
    if (k_TryDirectDaemon)
    {
        std::vector<std::pair<std::string, std::string>> daemonEnv = origin;
        if (!request.m_SuppressTtyProgress && Agni::Progress::CurrentMode() == Agni::Progress::Mode::Tty)
        {
            // A detached daemon has no attached console; suppress TTY progress lines
            // rather than letting `\r` updates land in captured stderr.
            for (auto& [k, v] : daemonEnv)
            {
                if (k == "AGNI_PROGRESS")
                {
                    v = "never";
                }
                else if (k == "AGNI_INTERNAL_PROGRESS_CONSOLE")
                {
                    v.clear();
                }
            }
        }
        auto req = Agni::BuildDaemonCompileReq(command, daemonEnv, true);
        Agni::DaemonCompileResp resp;
        if (Agni::DaemonTryCompile(Agni::k_CompilerBuildId, m_Compiler, std::move(req), resp, true,
                                   request.m_DaemonPoolSlot))
        {
            out.m_Compiler = Agni::ProcessOutput{resp.m_ExitCode, std::move(resp.m_StdoutBytes),
                                                 std::move(resp.m_StderrBytes), false};
            usedDirectDaemon = true;
        }
    }
    if (!usedDirectDaemon)
    {
        std::vector<std::string> fallbackCommand = command;
        if (k_TryDirectDaemon)
        {
            // Direct IPC failed or timed out. Disable the daemon for the child
            // process.
            fallbackCommand.erase(std::remove(fallbackCommand.begin() + 1, fallbackCommand.end(), "--daemon"),
                                  fallbackCommand.end());
            fallbackCommand.emplace_back("--no-daemon");
        }
        const std::vector<std::string> k_DropHint{"AGNI_INTERNAL_NOOP_CHECKED", "AGNI_INTERNAL_CHECK_CACHE_CHECKED"};
        auto captured = Agni::TryCaptureProcess(fallbackCommand, SIZE_MAX, false, 0, nullptr,
                                                k_CompilerMatchesToolchain ? nullptr : &k_DropHint, &origin);
        if (!captured)
        {
            return std::unexpected(Project::Error("PKG0002", captured.error()));
        }
        out.m_Compiler = std::move(*captured);
    }
    if (m_ExplainCache && !request.m_NoopExplain.empty())
    {
#ifdef _WIN32
        std::string translated;
        for (const char k_C : request.m_NoopExplain)
        {
            if (k_C == '\n')
            {
                translated += '\r';
            }
            translated += k_C;
        }
        out.m_Compiler->m_Err = translated + out.m_Compiler->m_Err;
#else
        out.m_Compiler->m_Err = request.m_NoopExplain + out.m_Compiler->m_Err;
#endif
    }
    out.m_Phases.push_back({request.m_Checking ? "compiler_check" : "compiler_build_and_link",
                            ElapsedMilliseconds(k_PhaseStart), std::nullopt});
    if (request.m_TimingsFile)
    {
        AppendCompilerPhaseBreakdown(*request.m_TimingsFile, request.m_Checking, out.m_Phases);
    }
    return {};
}
} // namespace Agni::Cli
