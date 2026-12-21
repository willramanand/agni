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
#include "daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileAttempt.hpp"
#include "driver/FileExport.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/RequestScope.hpp"
#include "driver/SummaryRetry.hpp"
#include "native_tools.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "progress.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceLimits.hpp"
#include "stack.hpp"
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
    set_diagnostic_color(false);
    set_diagnostic_style(DiagnosticStyle::Short);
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
        progress::set_capture_stderr(true);
        (void)DaemonConsumeCacheHit();
    }

    ~DaemonRequestGuard()
    {
        progress::stop();
        progress::set_capture_stderr(false);
        SetStderrIsTerminalOverride(std::nullopt);
        SetProcessPriority(m_Priority);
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
    uint32_t poolSlot = 0;
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg.starts_with("--idle-timeout="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(15)))
            {
                idleOverride = *k_V;
            }
        }
        else if (k_Arg.starts_with("--max-rss-mib="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(14)))
            {
                maxRssOverride = *k_V;
            }
        }
        else if (k_Arg.starts_with("--pool-slot="))
        {
            if (const auto k_V = Agni::ParseCount(k_Arg.substr(12)); k_V && *k_V < daemon_max_pool_workers)
            {
                poolSlot = static_cast<uint32_t>(*k_V);
            }
        }
    }

    DaemonServeOptions opts;
    opts.idle_timeout_secs =
        idleOverride ? resolve_daemon_idle_secs(idleOverride)
                     : (poolSlot > 0 ? std::min<uint64_t>(resolve_daemon_idle_secs(), daemon_pool_worker_idle_secs)
                                     : resolve_daemon_idle_secs());
    opts.max_rss_mib = resolve_daemon_max_rss_mib(maxRssOverride);
    opts.pool_slot = poolSlot;
    opts.build_id = Agni::k_CompilerBuildId;
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        std::cerr << k_ToolName << ": fatal error: " << k_Exe.error() << '\n';
        return 1;
    }
    opts.compiler_exe = *k_Exe;

    // Snapshot baseline forwarded environment once before serving any requests.
    ForwardedEnvironment baselineEnv;
    for (auto& [k, v] : collect_daemon_client_env())
    {
        std::string canon = CanonicalEnvKey(k);
        baselineEnv.emplace(std::move(canon), std::make_pair(std::move(k), std::move(v)));
    }
    const std::string k_DaemonArgv0 = argc > 0 && argv[0] ? std::string(argv[0]) : std::string();
    const ProcessPriority k_DaemonPriority = ResolveProcessPriority("");
    const auto k_NativeIdentity = native_tools::loaded_identity();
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
            resp.exit_code = 1;
            resp.stderr_bytes = "agni: error: cannot restore worker state, restart the daemon\n";
            return resp;
        }
        {
            ForwardedEnvironment forwarded;
            forwarded.reserve(req.env.size());
            for (const auto& [k_Key, k_Value] : req.env)
            {
                if (is_daemon_forwarded_env_key(k_Key))
                {
                    forwarded[CanonicalEnvKey(k_Key)] = {k_Key, k_Value};
                }
            }

            RequestScope scope(reusable);
            scope.Capture(outBuf, errBuf);
            const auto k_CwdError = scope.EnterDirectory(std::filesystem::path(req.cwd));
            auto envResult = scope.ApplyEnvironment(baselineEnv, forwarded);
            DaemonRequestGuard guard(k_DaemonPriority);
            guard.Begin(req.stderr_tty);
            if (k_CwdError)
            {
                std::cerr << k_ToolName << ": error: cannot change working directory to '" << req.cwd
                          << "': " << k_CwdError.message() << '\n';
                resp.exit_code = 1;
            }
            else if (!envResult)
            {
                std::cerr << k_ToolName << ": error: " << envResult.error() << '\n';
                resp.exit_code = 1;
            }
            else if (native_tools::loaded_identity() != k_NativeIdentity)
            {
                // A user-provided socket bypasses the computed endpoint key.
                std::cerr << k_ToolName << ": native libraries changed, restart the daemon "
                          << "or set AGNI_DAEMON=off\n";
                resp.exit_code = 1;
            }
            else
            {
                std::vector<std::string> argsCopy = req.argv;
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
                resp.exit_code = Agni::run_on_frontend_stack(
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
                                SetStderrIsTerminalOverride(req.stderr_tty);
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
            resp.daemon_hit = DaemonConsumeCacheHit();
        }
        resp.stdout_bytes = outBuf.str();
        resp.stderr_bytes = errBuf.str();
        return resp;
    };

    return daemon_serve(opts, k_HandleCompile, &DaemonCacheEvictAll, &DaemonCacheTotalEntries);
}

} // namespace Agni
