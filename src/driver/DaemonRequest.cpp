#include "driver/DaemonRequest.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "DiagnosticRender.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileAttempt.hpp"
#include "driver/FileExport.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/RequestScope.hpp"
#include "driver/SummaryRetry.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceLimits.hpp"
#include "Stack.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;

void ResetCompilerGlobals()
{
    SetFrontendJobs(0);
    SetErrorLimit(k_DefaultErrorLimit);
    SetBorrowWorkScale(k_DefaultBorrowWorkScale);
    ClearPackageNames();
    SetDiagnosticColor(false);
    SetDiagnosticStyle(DiagnosticStyle::Short);
}

auto CanonicalEnvKey(std::string_view key) -> std::string
{
    std::string out(key);
#ifdef _WIN32
    for (char& c : out)
    {
        if (c >= 'a' && c <= 'z')
        {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
#endif
    return out;
}

// Compiler globals are independent of the capture buffers and process
// environment. Stop any progress writer before detaching its output.
class DaemonRequestGuard
{
public:
    explicit DaemonRequestGuard(ProcessPriority priority) : m_Priority(priority)
    {
    }
    DaemonRequestGuard(const DaemonRequestGuard&) = delete;
    auto operator=(const DaemonRequestGuard&) -> DaemonRequestGuard& = delete;

    void Begin(bool terminal)
    {
        ResetCompilerGlobals();
        SetStderrIsTerminalOverride(terminal);
        Progress::SetCaptureStderr(true);
        (void)DaemonConsumeCacheHit();
        DaemonClearTransientBytes();
    }

    ~DaemonRequestGuard()
    {
        Progress::Stop();
        Progress::SetCaptureStderr(false);
        SetStderrIsTerminalOverride(std::nullopt);
        SetProcessPriority(m_Priority);
        DaemonClearTransientBytes();
        ResetCompilerGlobals();
    }

private:
    ProcessPriority m_Priority;
};

} // namespace

auto RunDaemonServer(int argc, char* const* argv, const FileExporter& exporter) -> int
{
    std::optional<uint64_t> idleOverride;
    std::optional<uint64_t> maxRssOverride;
    std::optional<std::string> budgetProfileOverride;
    std::optional<uint64_t> cacheBudgetOverride;
    uint32_t poolSlot = 0;
    constexpr std::string_view k_BudgetProfilePrefix = "--budget-profile=";
    constexpr std::string_view k_CacheBudgetPrefix = "--cache-budget=";
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg.starts_with("--idle-timeout="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(15)))
            {
                idleOverride = k_V;
            }
        }
        else if (k_Arg.starts_with("--max-rss-mib="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(14)))
            {
                maxRssOverride = k_V;
            }
        }
        else if (k_Arg.starts_with("--pool-slot="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(12)); k_V && *k_V < k_DaemonMaxPoolWorkers)
            {
                poolSlot = static_cast<uint32_t>(*k_V);
            }
        }
        else if (k_Arg.starts_with(k_BudgetProfilePrefix))
        {
            const std::string_view k_Val = k_Arg.substr(k_BudgetProfilePrefix.size());
            const auto k_Profile = ParseDaemonBudgetProfile(k_Val);
            if (!k_Profile)
            {
                std::cerr << k_ToolName << ": error: invalid --budget-profile value: " << k_Val << '\n';
                return 1;
            }
            budgetProfileOverride = std::string(DaemonBudgetProfileName(*k_Profile));
        }
        else if (k_Arg.starts_with(k_CacheBudgetPrefix))
        {
            const std::string_view k_Val = k_Arg.substr(k_CacheBudgetPrefix.size());
            const auto k_Bytes = ParseDaemonBudgetSize(k_Val);
            if (!k_Bytes)
            {
                std::cerr << k_ToolName << ": error: invalid --cache-budget value: " << k_Val << '\n';
                return 1;
            }
            cacheBudgetOverride = *k_Bytes;
        }
    }

    DaemonServeOptions opts;
    opts.m_IdleTimeoutSecs =
        idleOverride ? ResolveDaemonIdleSecs(idleOverride)
                     : (poolSlot > 0 ? std::min<uint64_t>(ResolveDaemonIdleSecs(), k_DaemonPoolWorkerIdleSecs)
                                     : ResolveDaemonIdleSecs());
    opts.m_MaxRssMib = ResolveDaemonMaxRssMib(maxRssOverride);
    opts.m_PoolSlot = poolSlot;
    opts.m_BuildId = Agni::k_CompilerBuildId;
    opts.m_BudgetProfile = budgetProfileOverride;
    opts.m_CacheBudgetBytes = cacheBudgetOverride;
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        std::cerr << k_ToolName << ": fatal error: " << k_Exe.error() << '\n';
        return 1;
    }
    opts.m_CompilerExe = *k_Exe;

    const std::optional<std::string_view> k_ProfileView =
        budgetProfileOverride ? std::optional<std::string_view>(*budgetProfileOverride) : std::nullopt;
    DaemonRefreshBudgetFromEnv(k_ProfileView, cacheBudgetOverride);

    // Snapshot baseline forwarded environment once before serving any requests.
    ForwardedEnvironment baselineEnv;
    for (auto& [k, v] : CollectDaemonClientEnv())
    {
        std::string canon = CanonicalEnvKey(k);
        baselineEnv.emplace(std::move(canon), std::make_pair(std::move(k), std::move(v)));
    }
    const std::string k_DaemonArgv0 = argc > 0 && argv[0] ? std::string(argv[0]) : std::string();
    const ProcessPriority k_DaemonPriority = ResolveProcessPriority("");
    const auto k_NativeIdentity = NativeTools::LoadedIdentity();
    std::mutex reqMu;
    bool reusable = true;

    const auto k_HandleCompile = [&](const DaemonCompileReq& req) -> DaemonCompileResp
    {
        const std::lock_guard<std::mutex> k_Lock(reqMu);
        std::ostringstream outBuf;
        std::ostringstream errBuf;
        DaemonCompileResp resp;
        if (!reusable)
        {
            resp.m_ExitCode = 1;
            resp.m_StderrBytes = "agni: error: cannot restore worker state, restart the daemon\n";
            return resp;
        }
        {
            ForwardedEnvironment forwarded;
            forwarded.reserve(req.m_Env.size());
            for (const auto& [k_Key, k_Value] : req.m_Env)
            {
                if (IsDaemonForwardedEnvKey(k_Key))
                {
                    forwarded[CanonicalEnvKey(k_Key)] = {k_Key, k_Value};
                }
            }

            RequestScope scope(reusable);
            scope.Capture(outBuf, errBuf);
            const auto k_CwdError = scope.EnterDirectory(std::filesystem::path(req.m_Cwd));
            auto envResult = scope.ApplyEnvironment(baselineEnv, forwarded);
            DaemonRequestGuard guard(k_DaemonPriority);
            guard.Begin(req.m_StderrTty);
            if (k_CwdError)
            {
                std::cerr << k_ToolName << ": error: cannot change working directory to '" << req.m_Cwd
                          << "': " << k_CwdError.message() << '\n';
                resp.m_ExitCode = 1;
            }
            else if (!envResult)
            {
                std::cerr << k_ToolName << ": error: " << envResult.error() << '\n';
                resp.m_ExitCode = 1;
            }
            else if (NativeTools::LoadedIdentity() != k_NativeIdentity)
            {
                // A user-provided socket bypasses the computed endpoint key.
                std::cerr << k_ToolName << ": native libraries changed, restart the daemon "
                          << "or set AGNI_DAEMON=off\n";
                resp.m_ExitCode = 1;
            }
            else
            {
                std::vector<std::string> argsCopy = req.m_Argv;
                if (argsCopy.empty())
                {
                    argsCopy.push_back(k_DaemonArgv0);
                }
                std::vector<char*> cargv;
                cargv.reserve(argsCopy.size() + 1);
                for (auto& a : argsCopy)
                {
                    cargv.push_back(a.data());
                }
                cargv.push_back(nullptr);
                ClearThreadBail();
                resp.m_ExitCode = Agni::RunOnFrontendStack(
                    [&]
                    {
                        const auto k_Outcome = RunWithSummaryRetry(
                            [&](FileAttempt attempt) -> FileAttemptOutcome
                            {
                                bool stale = false;
                                const int k_Code = RunFileAttempt(static_cast<int>(argsCopy.size()), cargv.data(),
                                                                  exporter, attempt, &stale);
                                return {k_Code, stale};
                            },
                            [&]
                            {
                                scope.DiscardOutput();
                                ResetCompilerGlobals();
                                ClearThreadBail();
                                SetStderrIsTerminalOverride(req.m_StderrTty);
                            });
                        if (k_Outcome.m_SummaryStale)
                        {
                            std::cerr << k_ToolName << ": fatal error: stale module summary\n";
                            return 1;
                        }
                        return k_Outcome.m_ExitCode;
                    });
                ClearThreadBail();
            }
            resp.m_DaemonHit = DaemonConsumeCacheHit();
        }
        resp.m_StdoutBytes = outBuf.str();
        resp.m_StderrBytes = errBuf.str();
        return resp;
    };

    return DaemonServe(opts, k_HandleCompile, &DaemonCacheEvictAll, &DaemonCacheTotalEntries);
}

} // namespace Agni
