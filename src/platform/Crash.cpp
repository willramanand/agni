#include "platform/Crash.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <utility>

#include "platform/FaultLine.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <excpt.h>
#include <process.h>
#include <signal.h>
#include <stdlib.h>
#include <windows.h>  // IWYU pragma: keep
#else
#include <unistd.h>

#include <cerrno>
#include <vector>
#endif

namespace Agni {
namespace {
// The active guard's envelope; read by the handlers only. Atomic (lock-free, so
// a signal handler may load it) so a handler never sees a torn or reordered
// pointer while a guard is entered or left.
std::atomic<const CrashEnvelope*> active{nullptr};
static_assert(
    std::atomic<const CrashEnvelope*>::is_always_lock_free,
    "the crash handlers read the active envelope from a signal handler");
// Set once by the first fault (crash or LLVM fatal error) of the process: that
// thread writes the report and ends the process; any later one parks (P1c 13:
// CGUs fault on worker threads).
std::atomic<bool> claimed{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "the crash handlers claim the report from a signal handler");
// Whether the calling thread is under the active guard (its constructor's
// thread, or inside a ThreadScope). Read by the handlers: static TLS on POSIX
// (initial-exec, no lazy allocation in a signal handler).
#ifdef _WIN32
thread_local bool guarded = false;
#else
[[gnu::tls_model("initial-exec")]] thread_local bool guarded = false;
#endif
// Whether the calling thread claimed the report (ClaimReport): a fault while
// it writes the report re-enters a handler on this thread, which must end the
// process, not park.
#ifdef _WIN32
thread_local bool reporting = false;
#else
[[gnu::tls_model("initial-exec")]] thread_local bool reporting = false;
#endif

// Writes all of `size` bytes to `fd`, ignoring failure (nothing better can be
// done). Async-signal safe: WriteFile / write only.
void WriteAll(int fd, const char* data, size_t size) {
#ifdef _WIN32
  auto handle = GetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
  while (size > 0) {
    DWORD written = 0;
    const auto chunk =
        static_cast<DWORD>(size > 0x10000000 ? 0x10000000 : size);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE ||
        !WriteFile(handle, data, chunk, &written, nullptr) || written == 0) {
      return;
    }
    data += written;
    size -= written;
  }
#else
  while (size > 0) {
    const auto written = ::write(fd, data, size);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return;
    }
    data += written;
    size -= static_cast<size_t>(written);
  }
#endif
}
void WriteToFd(void* fd, const char* data, size_t size) {
  WriteAll(*static_cast<const int*>(fd), data, size);
}
[[noreturn]] void EndProcess(int status) {
#ifdef _WIN32
  // No DLL detach or CRT teardown: the process state is not trusted after a
  // fault.
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
#endif
  _exit(status);
}
// The first caller returns and writes the report; every later one on another
// thread waits here for the first to end the process. A later one on the
// reporting thread (the report itself faulted) would wait for itself forever:
// it ends the process instead, the report as far as it got. Async-signal safe:
// one lock-free exchange, then pause / Sleep.
void ClaimReport() {
  if (reporting) {
    static const char kAgniNote[] =
        "\nagni: internal compiler error: crashed while reporting\n";
    WriteAll(2, kAgniNote, sizeof kAgniNote - 1);
    EndProcess(kCrashExitCode);
  }
  if (!claimed.exchange(true)) {
    reporting = true;
    return;
  }
  for (;;) {
#ifdef _WIN32
    Sleep(INFINITE);
#else
    pause();
#endif
  }
}
void WriteCrash() {
  ClaimReport();
  // The report starts on a clean line, not after a half-drawn progress line.
  ClearFaultLine();
  if (const auto* envelope = active.load()) {
    WriteAll(envelope->fd, envelope->crash.data(), envelope->crash.size());
  } else {
    static const char kAgniFallback[] =
        "agni: internal compiler error: compiler crashed\n";
    WriteAll(2, kAgniFallback, sizeof kAgniFallback - 1);
  }
}

#ifdef _WIN32
LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* /*exception*/) {
  if (!guarded) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  WriteCrash();
  EndProcess(kCrashExitCode);
}
// abort() in Agni's own CRT (std::terminate, a CRT check, a failed assert)
// raises SIGABRT before it fast-fails; the fast fail itself bypasses every
// exception filter. Outside the guard the handler returns and abort() goes on
// to end the process (status 3).
void OnAbort(int /*signal*/) {
  if (!guarded) {
    return;
  }
  WriteCrash();
  EndProcess(kCrashExitCode);
}
constexpr unsigned kAbortBehaviorMask = _WRITE_ABORT_MSG | _CALL_REPORTFAULT;
#else
constexpr int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr size_t kCrashSignalCount =
    sizeof kCrashSignals / sizeof kCrashSignals[0];
// Room for the handler (write + _exit) even after a stack overflow; MINSIGSTKSZ
// is not a constant on every libc.
constexpr size_t kAlternateStackSize = size_t{64} * 1024;
// Outside the guard: the default action, re-raised (pending while the handler
// runs, delivered on return; a hardware fault re-executes and takes it at
// once).
void OnSignal(int signal) {
  if (!guarded) {
    struct sigaction fallback{};
    fallback.sa_handler = SIG_DFL;
    sigemptyset(&fallback.sa_mask);
    sigaction(signal, &fallback, nullptr);
    raise(signal);
    return;
  }
  WriteCrash();
  EndProcess(kCrashExitCode);
}
// The calling thread's alternate signal stack (room for the handlers after a
// stack overflow): `memory` holds it, `old_stack` gets the previous one. False
// if sigaltstack refused it.
bool InstallAlternateStack(std::vector<char>& memory, stack_t& old_stack) {
  memory.resize(kAlternateStackSize);
  stack_t stack{};
  stack.ss_sp = memory.data();
  stack.ss_size = memory.size();
  return sigaltstack(&stack, &old_stack) == 0;
}
#endif
}  // namespace

struct CrashGuard::Saved {
  const CrashEnvelope* previous = nullptr;
  bool guarded = false;
#ifdef _WIN32
  LPTOP_LEVEL_EXCEPTION_FILTER filter = nullptr;
  _crt_signal_t abort_handler = SIG_DFL;
  unsigned abort_behavior = 0;
#else
  std::vector<char> stack;
  stack_t old_stack{};
  bool stack_set = false;
  struct sigaction old_actions[kCrashSignalCount]{};
#endif
};

CrashGuard::CrashGuard(CrashEnvelope envelope)
    : envelope_(std::move(envelope)), saved_(std::make_unique<Saved>()) {
  // Anything already buffered goes out before the handlers may write past the
  // buffers.
  std::cout.flush();
  std::cerr.flush();
  std::fflush(stdout);
  std::fflush(stderr);
  saved_->previous = active.exchange(&envelope_);
#ifdef _WIN32
  saved_->filter = SetUnhandledExceptionFilter(OnUnhandledException);
  saved_->abort_handler = std::signal(SIGABRT, OnAbort);
  // No "abort() has been called" report (a dialog in Debug builds) before the
  // handler runs.
  saved_->abort_behavior = _set_abort_behavior(0, kAbortBehaviorMask);
#else
  saved_->stack_set = InstallAlternateStack(saved_->stack, saved_->old_stack);
  struct sigaction action{};
  action.sa_handler = OnSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_ONSTACK;
  for (size_t i = 0; i < kCrashSignalCount; ++i) {
    sigaction(kCrashSignals[i], &action, &saved_->old_actions[i]);
  }
#endif
  saved_->guarded = guarded;
  guarded = true;
}
CrashGuard::~CrashGuard() {
  guarded = saved_->guarded;
#ifdef _WIN32
  _set_abort_behavior(saved_->abort_behavior, kAbortBehaviorMask);
  std::signal(SIGABRT, saved_->abort_handler == SIG_ERR
                           ? SIG_DFL
                           : saved_->abort_handler);
  SetUnhandledExceptionFilter(saved_->filter);
#else
  for (size_t i = 0; i < kCrashSignalCount; ++i) {
    sigaction(kCrashSignals[i], &saved_->old_actions[i], nullptr);
  }
  if (saved_->stack_set) {
    sigaltstack(&saved_->old_stack, nullptr);
  }
#endif
  active.store(saved_->previous);
}

#ifndef _WIN32
struct CrashGuard::ThreadScope::Stack {
  std::vector<char> memory;
  stack_t old_stack{};
  bool set = false;
  bool guarded = false;
};
CrashGuard::ThreadScope::ThreadScope() : stack_(std::make_unique<Stack>()) {
  stack_->set = InstallAlternateStack(stack_->memory, stack_->old_stack);
  stack_->guarded = guarded;
  guarded = true;
}
CrashGuard::ThreadScope::~ThreadScope() {
  guarded = stack_->guarded;
  if (stack_->set) {
    sigaltstack(&stack_->old_stack, nullptr);
  }
}
#else
// Windows: the unhandled-exception filter and the SIGABRT handler already run
// on the faulting thread's own stack; only the thread's membership changes.
CrashGuard::ThreadScope::ThreadScope() : previous_(guarded) { guarded = true; }
CrashGuard::ThreadScope::~ThreadScope() { guarded = previous_; }
#endif

void EscapeFatalReason(const char* reason, bool json, FatalReasonWriter write,
                       void* context) {
  // Fixed buffer, flushed when full: no allocation, so an LLVM fatal error
  // raised while the heap is unusable still gets its report.
  char buffer[256];
  size_t used = 0;
  const auto put = [&](const char* data, size_t size) {
    if (used + size > sizeof buffer) {
      write(context, buffer, used);
      used = 0;
    }
    for (size_t i = 0; i < size; ++i) {
      buffer[used++] = data[i];
    }
  };
  static const char kHex[] = "0123456789abcdef";
  for (const char* at = reason ? reason : ""; *at; ++at) {
    const auto byte = static_cast<unsigned char>(*at);
    if (byte > 0x7e) {
      // Not printable ASCII: JSON output stays valid UTF-8 whatever LLVM wrote.
      put("?", 1);
    } else if (!json) {
      put(byte < 0x20 ? "?" : at, 1);
    } else if (byte == '"') {
      put("\\\"", 2);
    } else if (byte == '\\') {
      put("\\\\", 2);
    } else if (byte == '\n') {
      put("\\n", 2);
    } else if (byte == '\r') {
      put("\\r", 2);
    } else if (byte == '\t') {
      put("\\t", 2);
    } else if (byte < 0x20) {
      const char escaped[] = {'\\',           'u', '0', '0', kHex[byte >> 4],
                              kHex[byte & 15]};
      put(escaped, sizeof escaped);
    } else {
      put(at, 1);
    }
  }
  if (used > 0) {
    write(context, buffer, used);
  }
}

void CrashFatalError(const char* reason) noexcept {
  // Called from report_fatal_error in ordinary context, but LLVM may hold its
  // own locks or have run out of memory: nothing here allocates; the envelope
  // was formatted before the guard. A fault already reporting on another thread
  // wins (this thread parks).
  ClaimReport();
  ClearFaultLine();
  const auto* envelope = active.load();
  int fd = envelope ? envelope->fd : 2;
  if (envelope) {
    WriteAll(fd, envelope->fatal_prefix.data(), envelope->fatal_prefix.size());
    if (envelope->refault_for_test) {
      RaiseCrashForTest();
    }
  } else {
    static const char kAgniPrefix[] = "agni: LLVM fatal error: ";
    WriteAll(fd, kAgniPrefix, sizeof kAgniPrefix - 1);
  }
  EscapeFatalReason(reason, envelope && envelope->json, WriteToFd, &fd);
  if (envelope) {
    WriteAll(fd, envelope->fatal_suffix.data(), envelope->fatal_suffix.size());
  } else {
    WriteAll(fd, "\n", 1);
  }
  EndProcess(kFatalExitCode);
}

void RaiseCrashForTest() {
#ifdef _WIN32
  RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
#else
  std::raise(SIGSEGV);
#endif
}
void AbortForTest() { std::abort(); }
}  // namespace Agni
