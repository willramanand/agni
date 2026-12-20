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
auto ActiveEnvelope() noexcept -> std::atomic<const CrashEnvelope*>&
{
    static constinit std::atomic<const CrashEnvelope*> active{nullptr};
    return active;
}
static_assert(std::atomic<const CrashEnvelope*>::is_always_lock_free,
              "the crash handlers read the active envelope from a signal handler");
// Set once by the first fault (crash or LLVM fatal error) of the process: that
// thread writes the report and ends the process; any later one parks (P1c 13:
// CGUs fault on worker threads).
auto ClaimedFlag() noexcept -> std::atomic<bool>&
{
    static constinit std::atomic<bool> claimed{false};
    return claimed;
}
static_assert(std::atomic<bool>::is_always_lock_free, "the crash handlers claim the report from a signal handler");
// Whether the calling thread is under the active guard (its constructor's
// thread, or inside a ThreadScope). Read by the handlers: static TLS on POSIX
// (initial-exec, no lazy allocation in a signal handler).
auto GuardedFlag() noexcept -> bool&
{
#ifdef _WIN32
    static constinit thread_local bool guarded = false;
#else
    [[gnu::tls_model("initial-exec")]]
    static constinit thread_local bool guarded = false;
#endif
    return guarded;
}
// Whether the calling thread claimed the report (ClaimReport): a fault while
// it writes the report re-enters a handler on this thread, which must end the
// process, not park.
auto ReportingFlag() noexcept -> bool&
{
#ifdef _WIN32
    static constinit thread_local bool reporting = false;
#else
    [[gnu::tls_model("initial-exec")]]
    static constinit thread_local bool reporting = false;
#endif
    return reporting;
}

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
        const auto k_Written = ::write(fd, data, size);
        if (k_Written < 0 && errno == EINTR)
        {
            continue;
        }
        if (k_Written <= 0)
        {
            return;
        }
        data += k_Written;
        size -= static_cast<size_t>(k_Written);
    }
#endif
}
void WriteToFd(void* fd, const char* data, size_t size)
{
    WriteAll(*static_cast<int*>(fd), data, size);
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
    if (ReportingFlag())
    {
        static const char k_AgniNote[] = "\nagni: internal compiler error: crashed while reporting\n";
        WriteAll(2, k_AgniNote, sizeof k_AgniNote - 1);
        EndProcess(k_CrashExitCode);
    }
    if (!ClaimedFlag().exchange(true))
    {
        ReportingFlag() = true;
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
    if (const auto* envelope = ActiveEnvelope().load())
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
auto WINAPI OnUnhandledException(EXCEPTION_POINTERS* /*exception*/) -> LONG
{
    if (!GuardedFlag())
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
    if (!GuardedFlag())
    {
        return;
    }
    WriteCrash();
    EndProcess(k_CrashExitCode);
}
constexpr unsigned k_AbortBehaviorMask = _WRITE_ABORT_MSG | _CALL_REPORTFAULT;
#else
constexpr int k_CrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr size_t k_CrashSignalCount = sizeof k_CrashSignals / sizeof k_CrashSignals[0];
// Room for the handler (write + _exit) even after a stack overflow; MINSIGSTKSZ
// is not a constant on every libc.
constexpr size_t k_AlternateStackSize = size_t{64} * 1024;
// Outside the guard: the default action, re-raised (pending while the handler
// runs, delivered on return; a hardware fault re-executes and takes it at
// once).
void OnSignal(int signal)
{
    if (!GuardedFlag())
    {
        struct sigaction fallback{};
        fallback.sa_handler = SIG_DFL;
        sigemptyset(&fallback.sa_mask);
        sigaction(signal, &fallback, nullptr);
        raise(signal);
        return;
    }
    WriteCrash();
    EndProcess(k_CrashExitCode);
}
// The calling thread's alternate signal stack (room for the handlers after a
// stack overflow): `memory` holds it, `old_stack` gets the previous one. False
// if sigaltstack refused it.
auto InstallAlternateStack(std::vector<char>& memory, stack_t& oldStack) -> bool
{
    memory.resize(k_AlternateStackSize);
    stack_t stack{};
    stack.ss_sp = memory.data();
    stack.ss_size = memory.size();
    return sigaltstack(&stack, &oldStack) == 0;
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
    std::vector<char> m_Stack;
    stack_t m_OldStack{};
    bool m_StackSet = false;
    struct sigaction m_OldActions[k_CrashSignalCount]{};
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
    m_Saved->m_Previous = ActiveEnvelope().exchange(&m_Envelope);
#ifdef _WIN32
    m_Saved->m_Filter = SetUnhandledExceptionFilter(OnUnhandledException);
    m_Saved->m_AbortHandler = std::signal(SIGABRT, OnAbort);
    // No "abort() has been called" report (a dialog in Debug builds) before the
    // handler runs.
    m_Saved->m_AbortBehavior = _set_abort_behavior(0, k_AbortBehaviorMask);
#else
    m_Saved->m_StackSet = InstallAlternateStack(m_Saved->m_Stack, m_Saved->m_OldStack);
    struct sigaction action{};
    action.sa_handler = OnSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    for (size_t i = 0; i < k_CrashSignalCount; ++i)
    {
        sigaction(k_CrashSignals[i], &action, &m_Saved->m_OldActions[i]);
    }
#endif
    m_Saved->m_Guarded = GuardedFlag();
    GuardedFlag() = true;
}
CrashGuard::~CrashGuard()
{
    GuardedFlag() = m_Saved->m_Guarded;
#ifdef _WIN32
    _set_abort_behavior(m_Saved->m_AbortBehavior, k_AbortBehaviorMask);
    std::signal(SIGABRT, m_Saved->m_AbortHandler == SIG_ERR ? SIG_DFL : m_Saved->m_AbortHandler);
    SetUnhandledExceptionFilter(m_Saved->m_Filter);
#else
    for (size_t i = 0; i < k_CrashSignalCount; ++i)
    {
        sigaction(k_CrashSignals[i], &m_Saved->m_OldActions[i], nullptr);
    }
    if (m_Saved->m_StackSet)
    {
        sigaltstack(&m_Saved->m_OldStack, nullptr);
    }
#endif
    ActiveEnvelope().store(m_Saved->m_Previous);
}

#ifndef _WIN32
struct CrashGuard::ThreadScope::Stack
{
    std::vector<char> m_Memory;
    stack_t m_OldStack{};
    bool m_Set = false;
    bool m_Guarded = false;
};
CrashGuard::ThreadScope::ThreadScope() : m_Stack(std::make_unique<Stack>())
{
    m_Stack->m_Set = InstallAlternateStack(m_Stack->m_Memory, m_Stack->m_OldStack);
    m_Stack->m_Guarded = GuardedFlag();
    GuardedFlag() = true;
}
CrashGuard::ThreadScope::~ThreadScope()
{
    GuardedFlag() = m_Stack->m_Guarded;
    if (m_Stack->m_Set)
    {
        sigaltstack(&m_Stack->m_OldStack, nullptr);
    }
}
#else
// Windows: the unhandled-exception filter and the SIGABRT handler already run
// on the faulting thread's own stack; only the thread's membership changes.
CrashGuard::ThreadScope::ThreadScope() : m_Previous(GuardedFlag())
{
    GuardedFlag() = true;
}
CrashGuard::ThreadScope::~ThreadScope()
{
    GuardedFlag() = m_Previous;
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
            const auto k_Unsigned = static_cast<unsigned>(k_Byte);
            const char k_Escaped[] = {'\\', 'u', '0', '0', k_Hex[k_Unsigned >> 4U], k_Hex[k_Unsigned & 0xFU]};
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
    const auto* envelope = ActiveEnvelope().load();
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
