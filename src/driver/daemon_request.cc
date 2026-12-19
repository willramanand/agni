#include "driver/daemon_request.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "build_id.hpp"
#include "codegen/pool.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "diagnostic_render.hpp"
#include "driver/file_export.h"
#include "driver/file_invocation.h"
#include "driver/summary_retry.h"
#include "native_tools.hpp"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "source/package_spelling.h"
#include "source/source_limits.h"
#include "stack.hpp"
#include "support/parse_count.h"
#include "support/tool_name.h"

namespace crux {
namespace {
namespace fs = std::filesystem;

void ResetCompilerGlobals() {
  set_frontend_jobs(0);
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

using BaselineEnvMap =
    std::unordered_map<std::string, std::pair<std::string, std::string>>;

// Strict per-request RAII isolation guard inside `agni --daemon-serve`.
// Captures stdout/stderr, applies & restores cwd and forwarded env vars, and
// resets all per-invocation globals even on exceptions.
class DaemonRequestGuard {
 public:
  DaemonRequestGuard(const DaemonCompileReq& req,
                     const BaselineEnvMap& baseline_env,
                     ProcessPriority daemon_priority,
                     std::ostringstream& out_buf, std::ostringstream& err_buf)
      : baseline_env_(baseline_env),
        daemon_priority_(daemon_priority),
        saved_cout_(std::cout.rdbuf(out_buf.rdbuf())),
        saved_cerr_(std::cerr.rdbuf(err_buf.rdbuf())) {
    std::error_code ec;
    saved_cwd_ = fs::current_path(ec);
    if (!req.cwd.empty()) {
      std::error_code cwd_ec;
      fs::current_path(fs::path(req.cwd), cwd_ec);
      if (cwd_ec) {
        cwd_error_ = cwd_ec.message();
      }
    }
    // Build requested env map (only forwarded keys), case-normalized on Windows
    // so e.g. `Path` vs `PATH` never deletes the baseline `PATH` on mismatch.
    std::unordered_map<std::string, std::pair<std::string, std::string>>
        req_env;
    req_env.reserve(req.env.size());
    for (const auto& [k, v] : req.env) {
      if (is_daemon_forwarded_env_key(k)) {
        req_env[CanonicalEnvKey(k)] = {k, v};
      }
    }
    // Unset any baseline forwarded variable not present in the client's env.
    for (const auto& [canon, orig_and_val] : baseline_env_) {
      if (!req_env.contains(canon)) {
        UnsetProcessVariable(orig_and_val.first);
        touched_keys_.insert(canon);
      }
    }
    // Apply all client forwarded variables.
    for (const auto& [canon, name_and_val] : req_env) {
      SetProcessVariable(name_and_val.first, name_and_val.second);
      touched_keys_.insert(canon);
    }
    ResetCompilerGlobals();
    SetStderrIsTerminalOverride(req.stderr_tty);
    progress::set_capture_stderr(true);
    (void)daemon_consume_cache_hit();
  }

  ~DaemonRequestGuard() {
    try {
      progress::stop();
      progress::set_capture_stderr(false);
      std::cout.flush();
      std::cerr.flush();
      std::cout.rdbuf(saved_cout_);
      std::cerr.rdbuf(saved_cerr_);
      ResetCompilerGlobals();
      SetStderrIsTerminalOverride(std::nullopt);
      SetProcessPriority(daemon_priority_);
      for (const auto& canon : touched_keys_) {
        if (const auto it = baseline_env_.find(canon);
            it != baseline_env_.end()) {
          SetProcessVariable(it->second.first, it->second.second);
        } else {
          UnsetProcessVariable(canon);
        }
      }
      if (!saved_cwd_.empty()) {
        std::error_code ec;
        fs::current_path(saved_cwd_, ec);
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch): destructor must not throw
    }
  }

  [[nodiscard]] const std::string& CwdError() const noexcept {
    return cwd_error_;
  }

  DaemonRequestGuard(const DaemonRequestGuard&) = delete;
  DaemonRequestGuard& operator=(const DaemonRequestGuard&) = delete;

 private:
  const BaselineEnvMap& baseline_env_;
  ProcessPriority daemon_priority_;
  std::streambuf* saved_cout_ = nullptr;
  std::streambuf* saved_cerr_ = nullptr;
  fs::path saved_cwd_;
  std::string cwd_error_;
  std::unordered_set<std::string> touched_keys_;
};

}  // namespace

int RunDaemonServer(int argc, char** argv, const FileExporter& exporter) {
  std::optional<uint64_t> idle_override;
  std::optional<uint64_t> max_rss_override;
  uint32_t pool_slot = 0;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg.starts_with("--idle-timeout=")) {
      if (const auto v = parse_count(std::string(arg.substr(15)))) {
        idle_override = *v;
      }
    } else if (arg.starts_with("--max-rss-mib=")) {
      if (const auto v = parse_count(std::string(arg.substr(14)))) {
        max_rss_override = *v;
      }
    } else if (arg.starts_with("--pool-slot=")) {
      if (const auto v = parse_count(std::string(arg.substr(12)));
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
  opts.build_id = CRUX_BUILD_ID;
  opts.compiler_exe = ExecutablePath();

  // Snapshot baseline forwarded environment once before serving any requests.
  BaselineEnvMap baseline_env;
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

  const auto handle_compile =
      [&](const DaemonCompileReq& req) -> DaemonCompileResp {
    const std::lock_guard<std::mutex> lock(req_mu);
    std::ostringstream out_buf;
    std::ostringstream err_buf;
    DaemonCompileResp resp;
    {
      DaemonRequestGuard guard(req, baseline_env, daemon_priority, out_buf,
                               err_buf);
      if (!guard.CwdError().empty()) {
        std::cerr << tool_name
                  << ": error: cannot change working directory to '" << req.cwd
                  << "': " << guard.CwdError() << '\n';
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
        try {
          resp.exit_code = crux::run_on_frontend_stack([&] {
            return RunWithSummaryRetry(
                [&](FileAttempt attempt) {
                  return RunFileAttempt(static_cast<int>(args_copy.size()),
                                        cargv.data(), exporter, attempt);
                },
                [&] {
                  std::cout.flush();
                  std::cerr.flush();
                  out_buf.str("");
                  out_buf.clear();
                  err_buf.str("");
                  err_buf.clear();
                  ResetCompilerGlobals();
                  SetStderrIsTerminalOverride(req.stderr_tty);
                });
          });
        } catch (const std::exception& error) {
          std::cerr << tool_name << ": fatal error: " << error.what() << '\n';
          resp.exit_code = 1;
        } catch (...) {
          std::cerr << tool_name << ": unknown fatal error\n";
          resp.exit_code = 1;
        }
      }
      resp.daemon_hit = daemon_consume_cache_hit();
    }
    resp.stdout_bytes = out_buf.str();
    resp.stderr_bytes = err_buf.str();
    return resp;
  };

  return daemon_serve(opts, handle_compile, &daemon_cache_evict_all,
                      &daemon_cache_total_entries);
}

}  // namespace crux
