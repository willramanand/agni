#include "driver/daemon_request.h"

#include <algorithm>
#include <cstdint>
#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "daemon.hpp"
#include "daemon/daemon_cache.h"
#include "diagnostic_render.hpp"
#include "diagnostics/recovery.h"
#include "driver/file_attempt.h"
#include "driver/file_export.h"
#include "driver/identity_record.h"
#include "driver/request_scope.h"
#include "driver/summary_retry.h"
#include "native_tools.hpp"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "source/package_spelling.h"
#include "source/source_limits.h"
#include "stack.hpp"
#include "support/count/ParseCount.hpp"
#include "support/tool_name.h"

namespace crux {
namespace {
namespace fs = std::filesystem;

void ResetCompilerGlobals() {
  SetFrontendJobs(0);
  set_error_limit(default_error_limit);
  set_borrow_work_scale(default_borrow_work_scale);
  clear_package_names();
  set_diagnostic_color(false);
  set_diagnostic_style(DiagnosticStyle::Short);
}

std::string CanonicalEnvKey(std::string_view key) {
  std::string out(key);
#ifdef _WIN32
  for (char& c : out) {
    if (c >= 'a' && c <= 'z') {
      c = static_cast<char>(c - 'a' + 'A');
    }
  }
#endif
  return out;
}

// Compiler globals are independent of the capture buffers and process
// environment. Stop any progress writer before detaching its output.
class DaemonRequestGuard {
 public:
  explicit DaemonRequestGuard(ProcessPriority priority) : priority_(priority) {}
  DaemonRequestGuard(const DaemonRequestGuard&) = delete;
  DaemonRequestGuard& operator=(const DaemonRequestGuard&) = delete;

  void Begin(bool terminal) {
    ResetCompilerGlobals();
    SetStderrIsTerminalOverride(terminal);
    progress::set_capture_stderr(true);
    (void)DaemonConsumeCacheHit();
  }

  ~DaemonRequestGuard() {
    progress::stop();
    progress::set_capture_stderr(false);
    SetStderrIsTerminalOverride(std::nullopt);
    SetProcessPriority(priority_);
    ResetCompilerGlobals();
  }

 private:
  ProcessPriority priority_;
};

}  // namespace

int RunDaemonServer(int argc, char** argv, const FileExporter& exporter) {
  std::optional<uint64_t> idle_override;
  std::optional<uint64_t> max_rss_override;
  uint32_t pool_slot = 0;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.starts_with("--idle-timeout=")) {
      if (const auto v = Agni::ParseCount(arg.substr(15))) {
        idle_override = *v;
      }
    } else if (arg.starts_with("--max-rss-mib=")) {
      if (const auto v = Agni::ParseCount(arg.substr(14))) {
        max_rss_override = *v;
      }
    } else if (arg.starts_with("--pool-slot=")) {
      if (const auto v = Agni::ParseCount(arg.substr(12));
          v && *v < daemon_max_pool_workers) {
        pool_slot = static_cast<uint32_t>(*v);
      }
    }
  }

  DaemonServeOptions opts;
  opts.idle_timeout_secs =
      idle_override
          ? resolve_daemon_idle_secs(idle_override)
          : (pool_slot > 0 ? std::min<uint64_t>(resolve_daemon_idle_secs(),
                                                daemon_pool_worker_idle_secs)
                           : resolve_daemon_idle_secs());
  opts.max_rss_mib = resolve_daemon_max_rss_mib(max_rss_override);
  opts.pool_slot = pool_slot;
  opts.build_id = crux::kCompilerBuildId;
  const auto exe = TryExecutablePath();
  if (!exe) {
    std::cerr << tool_name << ": fatal error: " << exe.error() << '\n';
    return 1;
  }
  opts.compiler_exe = *exe;

  // Snapshot baseline forwarded environment once before serving any requests.
  ForwardedEnvironment baseline_env;
  for (auto& [k, v] : collect_daemon_client_env()) {
    std::string canon = CanonicalEnvKey(k);
    baseline_env.emplace(std::move(canon),
                         std::make_pair(std::move(k), std::move(v)));
  }
  const std::string daemon_argv0 =
      argc > 0 && argv[0] ? std::string(argv[0]) : std::string();
  const ProcessPriority daemon_priority = ResolveProcessPriority("");
  const auto native_identity = native_tools::loaded_identity();
  std::mutex req_mu;
  bool reusable = true;

  const auto handle_compile =
      [&](const DaemonCompileReq& req) -> DaemonCompileResp {
    const std::lock_guard<std::mutex> lock(req_mu);
    std::ostringstream out_buf;
    std::ostringstream err_buf;
    DaemonCompileResp resp;
    if (!reusable) {
      resp.exit_code = 1;
      resp.stderr_bytes =
          "agni: error: cannot restore worker state, restart the daemon\n";
      return resp;
    }
    {
      ForwardedEnvironment forwarded;
      forwarded.reserve(req.env.size());
      for (const auto& [key, value] : req.env) {
        if (is_daemon_forwarded_env_key(key)) {
          forwarded[CanonicalEnvKey(key)] = {key, value};
        }
      }

      RequestScope scope(reusable);
      scope.Capture(out_buf, err_buf);
      auto cwd_error = scope.EnterDirectory(std::filesystem::path(req.cwd));
      auto env_result = scope.ApplyEnvironment(baseline_env, forwarded);
      DaemonRequestGuard guard(daemon_priority);
      guard.Begin(req.stderr_tty);
      if (cwd_error) {
        std::cerr << tool_name
                  << ": error: cannot change working directory to '" << req.cwd
                  << "': " << cwd_error.message() << '\n';
        resp.exit_code = 1;
      } else if (!env_result) {
        std::cerr << tool_name << ": error: " << env_result.error() << '\n';
        resp.exit_code = 1;
      } else if (native_tools::loaded_identity() != native_identity) {
        // A user-provided socket bypasses the computed endpoint key.
        std::cerr << tool_name
                  << ": native libraries changed, restart the daemon "
                  << "or set AGNI_DAEMON=off\n";
        resp.exit_code = 1;
      } else {
        std::vector<std::string> args_copy = req.argv;
        if (args_copy.empty()) {
          args_copy.push_back(daemon_argv0);
        }
        std::vector<char*> cargv;
        cargv.reserve(args_copy.size() + 1);
        for (auto& a : args_copy) {
          cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        ClearThreadBail();
#if defined(__cpp_exceptions)
        // Wave R6g-final: auto-eliminated under -fno-exceptions.
        try {
#endif
          resp.exit_code = crux::run_on_frontend_stack([&] {
            const auto outcome = RunWithSummaryRetry(
                [&](FileAttempt attempt) -> FileAttemptOutcome {
                  bool stale = false;
                  const int code = RunFileAttempt(
                      static_cast<int>(args_copy.size()), cargv.data(),
                      exporter, attempt, &stale);
                  return {code, stale};
                },
                [&] {
                  scope.DiscardOutput();
                  ResetCompilerGlobals();
                  ClearThreadBail();
                  SetStderrIsTerminalOverride(req.stderr_tty);
                });
            if (outcome.summary_stale) {
              std::cerr << tool_name
                        << ": fatal error: stale module summary\n";
              return 1;
            }
            return outcome.exit_code;
          });
#if defined(__cpp_exceptions)
        } catch (const std::exception& error) {
          std::cerr << tool_name << ": fatal error: " << error.what() << '\n';
          resp.exit_code = 1;
        } catch (...) {
          std::cerr << tool_name << ": unknown fatal error\n";
          resp.exit_code = 1;
        }
#endif
        ClearThreadBail();
      }
      resp.daemon_hit = DaemonConsumeCacheHit();
    }
    resp.stdout_bytes = out_buf.str();
    resp.stderr_bytes = err_buf.str();
    return resp;
  };

  return daemon_serve(opts, handle_compile, &DaemonCacheEvictAll,
                      &DaemonCacheTotalEntries);
}

}  // namespace crux
