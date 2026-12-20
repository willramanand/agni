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
#include <windows.h> // IWYU pragma: keep
#else
#include <unistd.h>

#include <cerrno>
#include <vector>
#endif

namespace Agni
{
namespace
{
// The active guard's envelope; read by the handlers only. Atomic (lock-free, so
// a signal handler may load it) so a handler never sees a torn or reordered
// pointer while a guard is entered or left.
std::atomic<const CrashEnvelope*> g_Active{nullptr};
static_assert(std::atomic<const CrashEnvelope*>::is_always_lock_free,
              "the crash handlers read the active envelope from a signal handler");
// Set once by the first fault (crash or LLVM fatal error) of the process: that
// thread writes the report and ends the process; any later one parks (P1c 13:
// CGUs fault on worker threads).
std::atomic<bool> g_Claimed{false};
static_assert(std::atomic<bool>::is_always_lock_free, "the crash handlers claim the report from a signal handler");
// Whether the calling thread is under the active guard (its constructor's
// thread, or inside a ThreadScope). Read by the handlers: static TLS on POSIX
// (initial-exec, no lazy allocation in a signal handler).
#ifdef _WIN32
thread_local bool g_Guarded = false;
#else
[[gnu::tls_model("initial-exec")]]
thread_local bool guarded = false;
#endif
// Whether the calling thread claimed the report (ClaimReport): a fault while
// it writes the report re-enters a handler on this thread, which must end the
// process, not park.
#ifdef _WIN32
thread_local bool g_Reporting = false;
#else
[[gnu::tls_model("initial-exec")]]
thread_local bool reporting = false;
#endif

// Writes all of `size` bytes to `fd`, ignoring failure (nothing better can be
// done). Async-signal safe: WriteFile / write only.
void WriteAll(int fd, const char* data, size_t size)
{
#ifdef _WIN32
    auto handle = GetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    while (size > 0)
    {
        DWORD written = 0;
        const auto k_Chunk = static_cast<DWORD>(size > 0x10000000 ? 0x10000000 : size);
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE ||
            !WriteFile(handle, data, k_Chunk, &written, nullptr) || written == 0)
        {
            return;
        }
        data += written;
        size -= written;
    }
#else
    while (size > 0)
    {
        const auto written = ::write(fd, data, size);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            return;
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
#endif
}
void WriteToFd(void* fd, const char* data, size_t size)
{
    WriteAll(*static_cast<const int*>(fd), data, size);
}
[[noreturn]]
void EndProcess(int status)
{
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
void ClaimReport()
{
    if (g_Reporting)
    {
        static const char k_AgniNote[] = "\nagni: internal compiler error: crashed while reporting\n";
        WriteAll(2, k_AgniNote, sizeof k_AgniNote - 1);
        EndProcess(k_CrashExitCode);
    }
    if (!g_Claimed.exchange(true))
    {
        g_Reporting = true;
        return;
    }
    for (;;)
    {
#ifdef _WIN32
        Sleep(INFINITE);
#else
        pause();
#endif
    }
}
void WriteCrash()
{
    ClaimReport();
    // The report starts on a clean line, not after a half-drawn progress line.
    ClearFaultLine();
    if (const auto* envelope = g_Active.load())
    {
        WriteAll(envelope->m_Fd, envelope->m_Crash.data(), envelope->m_Crash.size());
    }
    else
    {
        static const char k_AgniFallback[] = "agni: internal compiler error: compiler crashed\n";
        WriteAll(2, k_AgniFallback, sizeof k_AgniFallback - 1);
    }
}

#ifdef _WIN32
LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* /*exception*/)
{
    if (!g_Guarded)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    WriteCrash();
    EndProcess(k_CrashExitCode);
}
// abort() in Agni's own CRT (std::terminate, a CRT check, a failed assert)
// raises SIGABRT before it fast-fails; the fast fail itself bypasses every
// exception filter. Outside the guard the handler returns and abort() goes on
// to end the process (status 3).
void OnAbort(int /*signal*/)
{
    if (!g_Guarded)
    {
        return;
    }
    WriteCrash();
    EndProcess(k_CrashExitCode);
}
constexpr unsigned k_AbortBehaviorMask = _WRITE_ABORT_MSG | _CALL_REPORTFAULT;
#else
constexpr int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr size_t kCrashSignalCount = sizeof kCrashSignals / sizeof kCrashSignals[0];
// Room for the handler (write + _exit) even after a stack overflow; MINSIGSTKSZ
// is not a constant on every libc.
constexpr size_t kAlternateStackSize = size_t{64} * 1024;
// Outside the guard: the default action, re-raised (pending while the handler
// runs, delivered on return; a hardware fault re-executes and takes it at
// once).
void OnSignal(int signal)
{
    if (!guarded)
    {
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
bool InstallAlternateStack(std::vector<char>& memory, stack_t& old_stack)
{
    memory.resize(kAlternateStackSize);
    stack_t stack{};
    stack.ss_sp = memory.data();
    stack.ss_size = memory.size();
    return sigaltstack(&stack, &old_stack) == 0;
}
#endif
} // namespace

struct CrashGuard::Saved
{
    const CrashEnvelope* m_Previous = nullptr;
    bool m_Guarded = false;
#ifdef _WIN32
    LPTOP_LEVEL_EXCEPTION_FILTER m_Filter = nullptr;
    _crt_signal_t m_AbortHandler = SIG_DFL;
    unsigned m_AbortBehavior = 0;
#else
    std::vector<char> stack;
    stack_t old_stack{};
    bool stack_set = false;
    struct sigaction old_actions[kCrashSignalCount]{};
#endif
};

CrashGuard::CrashGuard(CrashEnvelope envelope) : m_Envelope(std::move(envelope)), m_Saved(std::make_unique<Saved>())
{
    // Anything already buffered goes out before the handlers may write past the
    // buffers.
    std::cout.flush();
    std::cerr.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    m_Saved->m_Previous = g_Active.exchange(&m_Envelope);
#ifdef _WIN32
    m_Saved->m_Filter = SetUnhandledExceptionFilter(OnUnhandledException);
    m_Saved->m_AbortHandler = std::signal(SIGABRT, OnAbort);
    // No "abort() has been called" report (a dialog in Debug builds) before the
    // handler runs.
    m_Saved->m_AbortBehavior = _set_abort_behavior(0, k_AbortBehaviorMask);
#else
    saved_->stack_set = InstallAlternateStack(saved_->stack, saved_->old_stack);
    struct sigaction action{};
    action.sa_handler = OnSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    for (size_t i = 0; i < kCrashSignalCount; ++i)
    {
        sigaction(kCrashSignals[i], &action, &saved_->old_actions[i]);
    }
#endif
    m_Saved->m_Guarded = g_Guarded;
    g_Guarded = true;
}
CrashGuard::~CrashGuard()
{
    g_Guarded = m_Saved->m_Guarded;
#ifdef _WIN32
    _set_abort_behavior(m_Saved->m_AbortBehavior, k_AbortBehaviorMask);
    std::signal(SIGABRT, m_Saved->m_AbortHandler == SIG_ERR ? SIG_DFL : m_Saved->m_AbortHandler);
    SetUnhandledExceptionFilter(m_Saved->m_Filter);
#else
    for (size_t i = 0; i < kCrashSignalCount; ++i)
    {
        sigaction(kCrashSignals[i], &saved_->old_actions[i], nullptr);
    }
    if (saved_->stack_set)
    {
        sigaltstack(&saved_->old_stack, nullptr);
    }
#endif
    g_Active.store(m_Saved->m_Previous);
}

#ifndef _WIN32
struct CrashGuard::ThreadScope::Stack
{
    std::vector<char> memory;
    stack_t old_stack{};
    bool set = false;
    bool guarded = false;
};
CrashGuard::ThreadScope::ThreadScope() : stack_(std::make_unique<Stack>())
{
    stack_->set = InstallAlternateStack(stack_->memory, stack_->old_stack);
    stack_->guarded = guarded;
    guarded = true;
}
CrashGuard::ThreadScope::~ThreadScope()
{
    guarded = stack_->guarded;
    if (stack_->set)
    {
        sigaltstack(&stack_->old_stack, nullptr);
    }
}
#else
// Windows: the unhandled-exception filter and the SIGABRT handler already run
// on the faulting thread's own stack; only the thread's membership changes.
CrashGuard::ThreadScope::ThreadScope() : m_Previous(g_Guarded)
{
    g_Guarded = true;
}
CrashGuard::ThreadScope::~ThreadScope()
{
    g_Guarded = m_Previous;
}
#endif

void EscapeFatalReason(const char* reason, bool json, FatalReasonWriter write, void* context)
{
    // Fixed buffer, flushed when full: no allocation, so an LLVM fatal error
    // raised while the heap is unusable still gets its report.
    char buffer[256];
    size_t used = 0;
    const auto k_Put = [&](const char* data, size_t size)
    {
        if (used + size > sizeof buffer)
        {
            write(context, buffer, used);
            used = 0;
        }
        for (size_t i = 0; i < size; ++i)
        {
            buffer[used++] = data[i];
        }
    };
    static const char k_Hex[] = "0123456789abcdef";
    for (const char* at = reason ? reason : ""; *at; ++at)
    {
        const auto k_Byte = static_cast<unsigned char>(*at);
        if (k_Byte > 0x7e)
        {
            // Not printable ASCII: JSON output stays valid UTF-8 whatever LLVM wrote.
            k_Put("?", 1);
        }
        else if (!json)
        {
            k_Put(k_Byte < 0x20 ? "?" : at, 1);
        }
        else if (k_Byte == '"')
        {
            k_Put("\\\"", 2);
        }
        else if (k_Byte == '\\')
        {
            k_Put("\\\\", 2);
        }
        else if (k_Byte == '\n')
        {
            k_Put("\\n", 2);
        }
        else if (k_Byte == '\r')
        {
            k_Put("\\r", 2);
        }
        else if (k_Byte == '\t')
        {
            k_Put("\\t", 2);
        }
        else if (k_Byte < 0x20)
        {
            const char k_Escaped[] = {'\\', 'u', '0', '0', k_Hex[k_Byte >> 4], k_Hex[k_Byte & 15]};
            k_Put(k_Escaped, sizeof k_Escaped);
        }
        else
        {
            k_Put(at, 1);
        }
    }
    if (used > 0)
    {
        write(context, buffer, used);
    }
}

void CrashFatalError(const char* reason) noexcept
{
    // Called from report_fatal_error in ordinary context, but LLVM may hold its
    // own locks or have run out of memory: nothing here allocates; the envelope
    // was formatted before the guard. A fault already reporting on another thread
    // wins (this thread parks).
    ClaimReport();
    ClearFaultLine();
    const auto* envelope = g_Active.load();
    int fd = envelope ? envelope->m_Fd : 2;
    if (envelope)
    {
        WriteAll(fd, envelope->m_FatalPrefix.data(), envelope->m_FatalPrefix.size());
        if (envelope->m_RefaultForTest)
        {
            RaiseCrashForTest();
        }
    }
    else
    {
        static const char k_AgniPrefix[] = "agni: LLVM fatal error: ";
        WriteAll(fd, k_AgniPrefix, sizeof k_AgniPrefix - 1);
    }
    EscapeFatalReason(reason, envelope && envelope->m_Json, WriteToFd, &fd);
    if (envelope)
    {
        WriteAll(fd, envelope->m_FatalSuffix.data(), envelope->m_FatalSuffix.size());
    }
    else
    {
        WriteAll(fd, "\n", 1);
    }
    EndProcess(k_FatalExitCode);
}

void RaiseCrashForTest()
{
#ifdef _WIN32
    RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
#else
    std::raise(SIGSEGV);
#endif
}
void AbortForTest()
{
    std::abort();
}
} // namespace Agni
