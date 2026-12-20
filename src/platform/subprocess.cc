#include "platform/subprocess.h"

#include <expected>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform/process_tuning.h"

#ifdef _WIN32
#include <process.h>

#include <cstddef>
// Process wait / kill for the timed RunProcess() (no <windows.h>: its macros
// clash here).
extern "C" {
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(
    void*, unsigned long);
__declspec(dllimport) int __stdcall TerminateProcess(void*, unsigned);
__declspec(dllimport) int __stdcall GetExitCodeProcess(void*, unsigned long*);
__declspec(dllimport) int __stdcall CloseHandle(void*);
}
#else
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>
#endif

namespace crux {

namespace {
// The timeout warning: whole seconds as "N s", anything else in milliseconds
// (500 ms is not "0 s", 1500 ms is not "1 s").
std::string TimeoutText(unsigned timeout_ms) {
  return timeout_ms >= 1000 && timeout_ms % 1000 == 0
             ? std::to_string(timeout_ms / 1000) + " s"
             : std::to_string(timeout_ms) + " ms";
}
}  // namespace
std::expected<int, std::string> TryRunProcess(
    const std::vector<std::string>& arguments, unsigned timeout_ms, bool tool) {
  if (arguments.empty()) {
    return std::unexpected("cannot launch empty command");
  }
  // Direct argv invocation: source paths are never interpreted by a shell.
  std::vector<const char*> argv;
  argv.reserve(arguments.size() + 1);
  for (const auto& a : arguments) {
    argv.push_back(a.c_str());
  }
  argv.push_back(nullptr);
#ifdef _WIN32
  // MS CRT spawn joins argv without quoting: protect whitespace and quotes.
  std::vector<std::string> quoted;
  quoted.reserve(arguments.size());
  for (const auto& a : arguments) {
    std::string q = "\"";
    size_t slashes = 0;
    for (char c : a) {
      if (c == '\\') {
        ++slashes;
        continue;
      }
      q.append(slashes * (c == '"' ? 2 : 1), '\\');
      slashes = 0;
      if (c == '"') {
        q += '\\';
      }
      q += c;
    }
    q.append(slashes * 2, '\\');
    q += '"';
    quoted.push_back(q);
  }
  argv.clear();
  for (const auto& a : quoted) {
    argv.push_back(a.c_str());
  }
  argv.push_back(nullptr);
  if (timeout_ms == 0 && !tool) {
    auto status = _spawnv(_P_WAIT, arguments[0].c_str(), argv.data());
    if (status == -1) {
      return std::unexpected("cannot launch " + arguments[0]);
    }
    return static_cast<int>(status);
  }
  // H1.6b (D524): bounded wait; a child past the deadline is terminated.
  const auto handle = _spawnv(_P_NOWAIT, arguments[0].c_str(), argv.data());
  if (handle == -1) {
    return std::unexpected("cannot launch " + arguments[0]);
  }
  // _spawnv(_P_NOWAIT) returns the process HANDLE as an intptr_t: the cast is
  // the documented API.
  auto* const child =
      reinterpret_cast<void*>(handle);  // NOLINT(performance-no-int-to-ptr)
  if (tool) {
    // P2 a6: Windows infers EcoQoS per process; a child of a high-QoS build is
    // not exempt.
    TuneChild(child);
  }
  const bool late =
      WaitForSingleObject(child, timeout_ms == 0 ? 0xFFFFFFFFul : timeout_ms) !=
      0;  // WAIT_OBJECT_0
  unsigned long code = 0;
  if (late) {
    TerminateProcess(child, 1);
    WaitForSingleObject(child, 0xFFFFFFFFul);
  } else {
    GetExitCodeProcess(child, &code);
  }
  CloseHandle(child);
  if (late) {
    return std::unexpected(arguments[0] + " timed out after " +
                           TimeoutText(timeout_ms));
  }
  return static_cast<int>(code);
#else
  auto pid = fork();
  if (pid < 0) {
    return std::unexpected("fork failed");
  }
  if (pid == 0) {
    if (tool) {
      TuneChild(nullptr);
    }
    execv(argv[0], const_cast<char* const*>(argv.data()));
    _exit(127);
  }
  int status = 0;
  if (timeout_ms != 0) {
    // H1.6b (D524): poll until the deadline, then SIGKILL + reap.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
      const auto done = waitpid(pid, &status, WNOHANG);
      if (done < 0) {
        return std::unexpected("waitpid failed");
      }
      if (done == pid) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        return std::unexpected(arguments[0] + " timed out after " +
                               TimeoutText(timeout_ms));
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  }
  if (waitpid(pid, &status, 0) < 0) {
    return std::unexpected("waitpid failed");
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

// Wave R6: remove once callers use Try*
int RunProcess(const std::vector<std::string>& arguments, unsigned timeout_ms,
               bool tool) {
  auto result = TryRunProcess(arguments, timeout_ms, tool);
  if (!result) {
    throw std::runtime_error(result.error());
  }
  return *result;
}

}  // namespace crux
