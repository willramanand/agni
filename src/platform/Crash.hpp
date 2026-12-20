#pragma once

// In-process containment of LLVM failures during code generation (fast-builds
// P1b D24). An LLVM fatal error (report_fatal_error) or a hardware fault while
// lowering or emitting the object would otherwise kill Agni with no diagnostic
// (or a host crash dialog / signal exit). Inside a CrashGuard both end the
// process with an E9001 report written from a buffer formatted before the
// guarded region started, so the handlers do no formatting, allocation or
// locking of their own.

#include <cstddef>
#include <memory>
#include <string>

namespace Agni
{
// What a fault writes instead of the normal diagnostics output.
struct CrashEnvelope
{
    // 1 (stdout, --format json) or 2 (stderr, human diagnostics).
    int m_Fd = 2;
    // The whole report for a crash (hardware fault, abort).
    std::string m_Crash;
    // The report around an LLVM fatal-error reason: fatal_prefix + reason +
    // fatal_suffix.
    std::string m_FatalPrefix, m_FatalSuffix;
    // The reason is written as the body of a JSON string (escaped), else with
    // bytes outside printable ASCII replaced by '?'.
    bool m_Json = false;
    // Test-only (AGNI_INTERNAL_IR_FAULT=llvm-fatal-refault): CrashFatalError
    // faults after its prefix, as if writing the report crashed.
    bool m_RefaultForTest = false;
};
// Exit status after a crash report (EX_SOFTWARE): an ordinary exit, never an
// exception or signal status, so callers and test harnesses see a failed
// compile, not a crashed host.
constexpr int k_CrashExitCode = 70;
// Exit status after an LLVM fatal-error report (LLVM's own fatal exit status).
constexpr int k_FatalExitCode = 1;

// RAII: from construction to destruction a hardware fault or abort() (Windows:
// an unhandled SEH exception or SIGABRT from Agni's CRT, with the abort message
// / fault report switched off; POSIX: SIGSEGV / SIGBUS / SIGILL / SIGFPE /
// SIGABRT, handled on an alternate signal stack) writes `envelope.crash` and
// exits with kCrashExitCode. CrashFatalError writes the fatal envelope.
// Flushes stdout / stderr on entry; restores the previous handlers (and
// alternate stack) on exit. One guard at a time per process. Only threads
// inside the guard are covered: the thread that constructed it and threads
// inside a ThreadScope. A fault on any other thread takes the default action
// (POSIX: the signal's default; Windows: the next exception filter). The first
// fault of the process reports and exits; a fault racing it on another thread
// parks that thread until the process ends, so exactly one report is written. A
// fault on the reporting thread itself (the report crashed) ends the process at
// once with kCrashExitCode.
class CrashGuard
{
public:
    explicit CrashGuard(CrashEnvelope envelope);
    ~CrashGuard();
    CrashGuard(const CrashGuard&) = delete;
    auto operator=(const CrashGuard&) -> CrashGuard& = delete;
    CrashGuard(CrashGuard&&) = delete;
    auto operator=(CrashGuard&&) -> CrashGuard& = delete;

    // RAII, on a worker thread while a CrashGuard is active on another thread
    // (P1c 13): puts the calling thread under the guard. POSIX: installs a
    // per-thread alternate signal stack (signal stacks are per thread, handlers
    // per process), restored on exit.
    class ThreadScope
    {
    public:
        ThreadScope();
        ~ThreadScope();
        ThreadScope(const ThreadScope&) = delete;
        auto operator=(const ThreadScope&) -> ThreadScope& = delete;
        ThreadScope(ThreadScope&&) = delete;
        auto operator=(ThreadScope&&) -> ThreadScope& = delete;

    private:
#ifdef _WIN32
        bool m_Previous = false;
#else
        struct Stack;
        std::unique_ptr<Stack> m_Stack;
#endif
    };

private:
    CrashEnvelope m_Envelope;
    struct Saved;
    std::unique_ptr<Saved> m_Saved;
};
// LLVMFatalErrorHandler (installed by LlvmFatalScope, backend/llvm/emit.h):
// writes the active guard's fatal envelope around `reason` and exits with
// kFatalExitCode. Without a guard it writes "agni: LLVM fatal error: <reason>"
// to stderr. Never returns: LLVM would abort() after a returning handler.
// Allocation-free: the reason is escaped through a fixed buffer.
[[noreturn]]
void CrashFatalError(const char* reason) noexcept;
// Writes `reason` (null = empty) as the body of a JSON string (`json`: quote,
// backslash and control bytes escaped) or plain (control bytes -> '?'); bytes
// above 0x7e become '?' in both. Calls `write` with chunks of at most 256
// bytes; allocates nothing.
using FatalReasonWriter = void (*)(void* context, const char* data, std::size_t size);
void EscapeFatalReason(const char* reason, bool json, FatalReasonWriter write, void* context);
// Test-only fault (AGNI_INTERNAL_IR_FAULT=llvm-crash): Windows
// RaiseException(ACCESS_VIOLATION), POSIX raise(SIGSEGV). Returns only if no
// handler ends the process.
void RaiseCrashForTest();
// Test-only abort (AGNI_INTERNAL_IR_FAULT=llvm-abort): std::abort() inside the
// guard.
[[noreturn]]
void AbortForTest();
} // namespace Agni
