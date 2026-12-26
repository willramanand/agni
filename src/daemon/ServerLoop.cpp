#include "Daemon.hpp"
#include "daemon/CompileWorker.hpp"
#include "daemon/ServerSpawn.hpp"
#include "daemon/Transport.hpp"

#include "daemon/DaemonCache.hpp"
#include "daemon/SnapshotCache.hpp"
#include "platform/ProcessTuning.hpp"
#include "support/ToolName.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <process.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{

auto StopRequestedFlag() noexcept -> std::atomic<bool>&
{
    static std::atomic<bool> stopRequested{false};
    return stopRequested;
}

#ifdef _WIN32
auto StopEventHandle() noexcept -> std::atomic<HANDLE>&
{
    static std::atomic<HANDLE> stopEvent{nullptr};
    return stopEvent;
}

auto WINAPI DaemonCtrlHandler(DWORD ctrlType) -> BOOL
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT ||
        ctrlType == CTRL_SHUTDOWN_EVENT)
    {
        StopRequestedFlag().store(true, std::memory_order_release);
        if (HANDLE ev = StopEventHandle().load(std::memory_order_acquire))
        {
            SetEvent(ev);
        }
        return TRUE;
    }
    return FALSE;
}

void DaemonSignalHandler(int)
{
    StopRequestedFlag().store(true, std::memory_order_release);
    if (HANDLE ev = StopEventHandle().load(std::memory_order_acquire))
    {
        SetEvent(ev);
    }
}
#else
void DaemonSignalHandler(int)
{
    StopRequestedFlag().store(true, std::memory_order_release);
}
#endif

using DaemonInternal::CompileWorker;
using DaemonInternal::CompileWorkerContext;
using DaemonInternal::DaemonNeutralWorkingDir;
using DaemonInternal::PendingCompile;
#ifdef _WIN32
using DaemonInternal::BuildOwnerOnlySd;
using DaemonInternal::PipeWaitClientCloseBounded;
using DaemonInternal::PipeWriteExactOverlapped;
using DaemonInternal::ReadFrameFromPipeOverlapped;
using DaemonInternal::Utf8ToUtf16;
using DaemonInternal::VerifyWindowsPipeClientIdentity;
#else
using DaemonInternal::EnsureSecureSocketDir;
using DaemonInternal::FdWriteExact;
using DaemonInternal::ReadFrameFromFd;
using DaemonInternal::VerifyPeerUid;
#endif

} // namespace

// --- Server loop (`agni --daemon-serve`) ---

auto DaemonServe(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& onEvict, const DaemonCacheCountCallback& cacheCount) -> int
{
    const std::string k_EndpointAddr =
        DaemonEndpointAddress(options.m_BuildId, options.m_CompilerExe, options.m_PoolSlot);
    if (k_EndpointAddr.empty())
    {
        std::fprintf(stderr, "%s: daemon: cannot determine local IPC endpoint\n", std::string(k_ToolName).c_str());
        return 1;
    }

    // Move to a neutral system working directory so an idle resident daemon never locks a
    // caller's project or temp directory on Windows or POSIX.
    if (const Fs::path k_NeutralDir = DaemonNeutralWorkingDir(options.m_CompilerExe); !k_NeutralDir.empty())
    {
        std::error_code cwdEc;
        Fs::current_path(k_NeutralDir, cwdEc);
    }

    // Apply low background scheduling priority (BelowNormal + EcoQoS opt-out on Windows) so a
    // resident daemon never interferes with foreground interactive apps.
    SetProcessPriority(ResolveProcessPriority(""));
    DaemonSetServerProcess(true);
    StopRequestedFlag().store(false, std::memory_order_release);
    DaemonSetRequestCancelled(false);
    if (options.m_BudgetProfile || options.m_CacheBudgetBytes)
    {
        const std::optional<std::string_view> k_ProfileView =
            options.m_BudgetProfile ? std::optional<std::string_view>(*options.m_BudgetProfile) : std::nullopt;
        DaemonRefreshBudgetFromEnv(k_ProfileView, options.m_CacheBudgetBytes);
    }

    struct ServerReset
    {
        ~ServerReset()
        {
            DaemonSetRequestCancelled(false);
            DaemonSetServerProcess(false);
        }
    } const k_ServerReset;

    const auto k_Started = std::chrono::steady_clock::now();
    const auto k_ElapsedSinceStartMs = [&]() -> int64_t
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_Started)
            .count();
    };
    std::atomic<int64_t> lastActivityMs{0};
    std::atomic<uint64_t> requestsServed{0};
    std::atomic<uint32_t> inflightCompiles{0};

    const auto k_MakeStatus = [&]() -> DaemonStatus
    {
        DaemonStatus s;
#ifdef _WIN32
        s.m_Pid = static_cast<uint64_t>(_getpid());
#else
        s.m_Pid = static_cast<uint64_t>(::getpid());
#endif
        s.m_UptimeSecs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - k_Started).count());
        s.m_RequestsServed = requestsServed.load(std::memory_order_acquire);
        s.m_RssMib = DaemonCurrentRssMib();
        s.m_CacheEntries = cacheCount ? cacheCount() : 0;
        s.m_DaemonSnapshotMemHit = DaemonSnapshotMemHitCount();
        s.m_BuildId = options.m_BuildId;
        s.m_Endpoint = k_EndpointAddr;
        const auto k_Snap = DaemonGetBudgetSnapshot();
        s.m_BudgetProfile = k_Snap.m_Config.m_ProfileName;
        s.m_BudgetSource = k_Snap.m_Config.m_Source;
        s.m_BudgetMode = std::string(DaemonBudgetModeName(k_Snap.m_Config.m_Mode));
        s.m_BudgetCombinedBytes = k_Snap.m_Config.m_CombinedTargetBytes;
        s.m_BudgetWorkerBytes = k_Snap.m_Config.m_WorkerTargetBytes;
        s.m_RetainedBytes = k_Snap.m_RetainedBytes;
        s.m_PinnedBytes = k_Snap.m_PinnedBytes;
        s.m_PinnedCount = k_Snap.m_PinnedCount;
        s.m_PeakTransientBytes = k_Snap.m_PeakTransientBytes;
        s.m_Trims = k_Snap.m_Trims;
        s.m_Evictions = k_Snap.m_TotalEvictions;
        s.m_AdmitBlocked = k_Snap.m_TotalAdmitBlocked;
        s.m_StalePublishSuppressed = k_Snap.m_StalePublishSuppressed;
        s.m_Cancellations = k_Snap.m_Cancellations;
        s.m_BudgetDetailJson = FormatDaemonBudgetSummaryJson(k_Snap);
        return s;
    };

    const auto k_CheckRssGuardrail = [&]() -> bool
    {
        if (options.m_MaxRssMib == 0)
        {
            return false;
        }
        if (DaemonCurrentRssMib() <= options.m_MaxRssMib)
        {
            return false;
        }
        if (onEvict)
        {
            onEvict();
        }
        // Re-check after evicting in-memory caches: if still over cap, exit cleanly so the next
        // request spawns a fresh daemon.
        return DaemonCurrentRssMib() > options.m_MaxRssMib;
    };

    CompileWorkerContext workerCtx{
        handler,           cacheCount,     k_CheckRssGuardrail, k_Started,
        lastActivityMs,    requestsServed, inflightCompiles,    StopRequestedFlag(),
#ifdef _WIN32
        StopEventHandle(),
#endif
    };

#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!BuildOwnerOnlySd(sd))
    {
        std::fprintf(stderr, "%s: daemon: failed to build owner-only security descriptor\n",
                     std::string(k_ToolName).c_str());
        return 1;
    }
    struct SdGuard
    {
        PSECURITY_DESCRIPTOR m_P;
        ~SdGuard()
        {
            if (m_P)
            {
                LocalFree(m_P);
            }
        }
    } const k_SdGuard{sd};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    constexpr DWORD k_MaxPipeInstances = 16;
    const std::wstring k_WidePipe = Utf8ToUtf16(k_EndpointAddr);
    const auto k_CreatePipeInstance = [&](bool first) -> HANDLE
    {
        const DWORD k_OpenMode =
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        return CreateNamedPipeW(k_WidePipe.c_str(), k_OpenMode,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                k_MaxPipeInstances, 65536, 65536, 0, &sa);
    };

    HANDLE pipe = k_CreatePipeInstance(true);
    if (pipe == INVALID_HANDLE_VALUE)
    {
        const DWORD k_Err = GetLastError();
        if (k_Err == ERROR_ACCESS_DENIED || k_Err == ERROR_PIPE_BUSY)
        {
            // Another daemon already owns this endpoint: exit cleanly.
            return 0;
        }
        std::fprintf(stderr, "%s: daemon: CreateNamedPipeW failed (error %lu)\n", std::string(k_ToolName).c_str(),
                     static_cast<unsigned long>(k_Err));
        return 1;
    }
    struct PipeGuard
    {
        HANDLE m_H;
        ~PipeGuard()
        {
            if (m_H != INVALID_HANDLE_VALUE)
            {
                CloseHandle(m_H);
            }
        }
    } pipeGuard{pipe};

    HANDLE connectEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connectEv || !stopEv)
    {
        if (connectEv)
        {
            CloseHandle(connectEv);
        }
        if (stopEv)
        {
            CloseHandle(stopEv);
        }
        return 1;
    }
    StopEventHandle().store(stopEv, std::memory_order_release);
    SetConsoleCtrlHandler(DaemonCtrlHandler, TRUE);
    std::signal(SIGINT, DaemonSignalHandler);
    std::signal(SIGTERM, DaemonSignalHandler);
    struct WinCleanup
    {
        HANDLE m_C, m_S;
        ~WinCleanup()
        {
            SetConsoleCtrlHandler(DaemonCtrlHandler, FALSE);
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            StopEventHandle().store(nullptr, std::memory_order_release);
            CloseHandle(m_C);
            CloseHandle(m_S);
        }
    } const k_WinCleanup{connectEv, stopEv};
    // Spawn worker AFTER WinCleanup so exception unwind always joins compile_thread before
    // closing stop_ev/connect_ev or the listening pipe handle.
    CompileWorker compileWorker(workerCtx);
    compileWorker.Start();

    bool shouldExit = false;
    while (!shouldExit && !StopRequestedFlag().load(std::memory_order_acquire))
    {
        ResetEvent(connectEv);
        OVERLAPPED ov{};
        ov.hEvent = connectEv;
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov))
        {
            connected = true;
        }
        else
        {
            const DWORD k_Err = GetLastError();
            if (k_Err == ERROR_PIPE_CONNECTED)
            {
                connected = true;
            }
            else if (k_Err == ERROR_IO_PENDING)
            {
                const HANDLE k_Waits[2] = {connectEv, stopEv};
                for (;;)
                {
                    const DWORD k_Rc = WaitForMultipleObjects(2, k_Waits, FALSE, 250);
                    if (k_Rc == WAIT_OBJECT_0)
                    {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != 0;
                        break;
                    }
                    if (k_Rc == WAIT_OBJECT_0 + 1 || StopRequestedFlag().load(std::memory_order_acquire))
                    {
                        DaemonNoteRequestCancelled();
                        CancelIoEx(pipe, &ov);
                        DWORD canceledN = 0;
                        (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
                        shouldExit = true;
                        break;
                    }
                    if (k_Rc == WAIT_TIMEOUT)
                    {
                        if (inflightCompiles.load(std::memory_order_acquire) == 0)
                        {
                            const int64_t k_NowMs = k_ElapsedSinceStartMs();
                            const int64_t k_LastMs = lastActivityMs.load(std::memory_order_acquire);
                            if (k_NowMs >= k_LastMs &&
                                static_cast<uint64_t>((k_NowMs - k_LastMs) / 1000) >= options.m_IdleTimeoutSecs)
                            {
                                CancelIoEx(pipe, &ov);
                                DWORD canceledN = 0;
                                (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
                                shouldExit = true;
                                break;
                            }
                        }
                        continue;
                    }
                    CancelIoEx(pipe, &ov);
                    DWORD canceledN = 0;
                    (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
                    shouldExit = true;
                    break;
                }
            }
            else
            {
                break;
            }
        }

        if (!connected || shouldExit)
        {
            break;
        }

        // Reject any client with a mismatched user SID, integrity level RID, or UAC elevation.
        if (!VerifyWindowsPipeClientIdentity(pipe))
        {
            DisconnectNamedPipe(pipe);
            continue;
        }

        DaemonFrame reqFrame;
        if (ReadFrameFromPipeOverlapped(pipe, reqFrame, 5000))
        {
            if (reqFrame.m_Type == DaemonMsgType::StatusReq)
            {
                if (reqFrame.m_Payload.empty())
                {
                    if (const auto k_Body = EncodeStatusResp(k_MakeStatus()))
                    {
                        if (const auto k_RespBytes = EncodeDaemonFrame(DaemonMsgType::StatusResp, *k_Body))
                        {
                            if (PipeWriteExactOverlapped(pipe, k_RespBytes->data(), k_RespBytes->size(), 5000))
                            {
                                PipeWaitClientCloseBounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                lastActivityMs.store(k_ElapsedSinceStartMs(), std::memory_order_release);
                continue;
            }
            if (reqFrame.m_Type == DaemonMsgType::StopReq)
            {
                if (reqFrame.m_Payload.empty())
                {
                    StopRequestedFlag().store(true, std::memory_order_release);
                    DaemonNoteRequestCancelled();
                    shouldExit = true;
                    if (const auto k_Body = EncodeStopResp(true))
                    {
                        if (const auto k_RespBytes = EncodeDaemonFrame(DaemonMsgType::StopResp, *k_Body))
                        {
                            if (PipeWriteExactOverlapped(pipe, k_RespBytes->data(), k_RespBytes->size(), 5000))
                            {
                                PipeWaitClientCloseBounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (reqFrame.m_Type == DaemonMsgType::CompileReq)
            {
                DaemonCompileReq creq;
                bool queued = false;
                if (DecodeCompileReq(reqFrame.m_Payload, creq) && creq.m_BuildId == options.m_BuildId)
                {
                    if (compileWorker.CanEnqueue())
                    {
                        HANDLE nextPipe = k_CreatePipeInstance(false);
                        if (nextPipe != INVALID_HANDLE_VALUE)
                        {
                            struct NextPipeGuard
                            {
                                HANDLE m_H;
                                ~NextPipeGuard()
                                {
                                    if (m_H != INVALID_HANDLE_VALUE)
                                    {
                                        CloseHandle(m_H);
                                    }
                                }
                            } nextPipeGuard{nextPipe};
                            if (compileWorker.TryEnqueue(PendingCompile{pipe, std::move(creq)}))
                            {
                                pipe = nextPipeGuard.m_H;
                                nextPipeGuard.m_H = INVALID_HANDLE_VALUE;
                                pipeGuard.m_H = pipe;
                                queued = true;
                            }
                        }
                    }
                }
                if (!queued)
                {
                    DisconnectNamedPipe(pipe);
                }
                continue;
            }
        }
        DisconnectNamedPipe(pipe);
    }
    // Close the listening pipe handle before joining compile_thread so the endpoint disappears
    // promptly on StopReq.
    if (StopRequestedFlag().load(std::memory_order_acquire))
    {
        DaemonNoteRequestCancelled();
    }
    if (pipeGuard.m_H != INVALID_HANDLE_VALUE)
    {
        CloseHandle(pipeGuard.m_H);
        pipeGuard.m_H = INVALID_HANDLE_VALUE;
    }
    compileWorker.StopAndJoin();
    if (onEvict)
    {
        onEvict();
    }
    return 0;
#else
    const Fs::path k_SockPath(k_EndpointAddr);
    if (!EnsureSecureSocketDir(k_SockPath.parent_path()))
    {
        std::fprintf(stderr, "%s: daemon: cannot secure socket directory %s\n", std::string(k_ToolName).c_str(),
                     k_SockPath.parent_path().c_str());
        return 1;
    }
    struct sockaddr_un addr{};
    if (k_EndpointAddr.size() >= sizeof(addr.sun_path))
    {
        std::fprintf(stderr, "%s: daemon: socket path exceeds sun_path limit\n", std::string(k_ToolName).c_str());
        return 1;
    }

    // Exclusive lockfile guarantees single daemon instance per endpoint and safe stale unlink.
    const Fs::path k_LockPath = k_SockPath.string() + ".lock";
    const int k_LockFd = ::open(k_LockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (k_LockFd < 0)
    {
        return 1;
    }
    struct LockGuard
    {
        int m_Fd;
        ~LockGuard()
        {
            if (m_Fd >= 0)
            {
                ::close(m_Fd);
            }
        }
    } const k_LockGuard{k_LockFd};
    if (::flock(k_LockFd, LOCK_EX | LOCK_NB) != 0)
    {
        // Another daemon already holds this endpoint: exit cleanly.
        return 0;
    }

    {
        struct stat existing{};
        if (::lstat(k_EndpointAddr.c_str(), &existing) == 0)
        {
            if (!S_ISSOCK(existing.st_mode))
            {
                return 1;
            }
            if (::unlink(k_EndpointAddr.c_str()) != 0)
            {
                return 1;
            }
        }
        else if (errno != ENOENT)
        {
            return 1;
        }
    }
    const int k_ListenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (k_ListenFd < 0)
    {
        return 1;
    }
    struct ListenGuard
    {
        int m_Fd;
        std::string m_Path;
        ~ListenGuard()
        {
            if (m_Fd >= 0)
            {
                ::close(m_Fd);
            }
            if (!m_Path.empty())
            {
                ::unlink(m_Path.c_str());
            }
        }
    } listenGuard{k_ListenFd, k_EndpointAddr};

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, k_EndpointAddr.data(), k_EndpointAddr.size() + 1);
    const mode_t k_OldUmask = ::umask(0077U);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const int k_BindRc = ::bind(k_ListenFd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr));
    ::umask(k_OldUmask);
    if (k_BindRc != 0)
    {
        return 1;
    }
    if (::chmod(k_EndpointAddr.c_str(), 0600U) != 0 || ::listen(k_ListenFd, 16) != 0)
    {
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = DaemonSignalHandler;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    // Spawn worker AFTER LockGuard and ListenGuard so exception unwind always joins
    // compile_thread before unlinking the socket or unlocking the lockfile.
    CompileWorker compileWorker(workerCtx);
    compileWorker.Start();

    bool shouldExit = false;
    while (!shouldExit && !StopRequestedFlag().load(std::memory_order_acquire))
    {
        struct pollfd pfd{};
        pfd.fd = k_ListenFd;
        pfd.events = POLLIN;
        const int k_Prc = ::poll(&pfd, 1, 250);
        if (k_Prc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (k_Prc == 0)
        {
            if (inflightCompiles.load(std::memory_order_acquire) == 0)
            {
                const int64_t k_NowMs = k_ElapsedSinceStartMs();
                const int64_t k_LastMs = lastActivityMs.load(std::memory_order_acquire);
                if (k_NowMs >= k_LastMs &&
                    static_cast<uint64_t>((k_NowMs - k_LastMs) / 1000) >= options.m_IdleTimeoutSecs)
                {
                    break;
                }
            }
            continue;
        }
        int clientFd = -1;
#ifdef __linux__
        clientFd = ::accept4(k_ListenFd, nullptr, nullptr, SOCK_CLOEXEC);
#else
        clientFd = ::accept(k_ListenFd, nullptr, nullptr);
        if (clientFd >= 0)
        {
            (void)::fcntl(clientFd, F_SETFD, FD_CLOEXEC);
        }
#endif
        if (clientFd < 0)
        {
            if (errno == EINTR || errno == EAGAIN)
            {
                continue;
            }
            break;
        }
        struct ClientGuard
        {
            int m_Fd;
            ~ClientGuard()
            {
                if (m_Fd >= 0)
                {
                    ::close(m_Fd);
                }
            }
        } clientGuard{clientFd};

        // Strictly verify peer UID matches current user before reading a single byte.
        if (!VerifyPeerUid(clientFd))
        {
            continue;
        }
#ifdef SO_NOSIGPIPE
        {
            const int k_One = 1;
            (void)::setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &k_One, sizeof(k_One));
        }
#endif
        DaemonFrame reqFrame;
        if (ReadFrameFromFd(clientFd, reqFrame, 5000))
        {
            if (reqFrame.m_Type == DaemonMsgType::StatusReq)
            {
                if (reqFrame.m_Payload.empty())
                {
                    if (const auto k_Body = EncodeStatusResp(k_MakeStatus()))
                    {
                        if (const auto k_RespBytes = EncodeDaemonFrame(DaemonMsgType::StatusResp, *k_Body))
                        {
                            (void)FdWriteExact(clientFd, k_RespBytes->data(), k_RespBytes->size(), 5000);
                        }
                    }
                }
                lastActivityMs.store(k_ElapsedSinceStartMs(), std::memory_order_release);
                continue;
            }
            if (reqFrame.m_Type == DaemonMsgType::StopReq)
            {
                if (reqFrame.m_Payload.empty())
                {
                    StopRequestedFlag().store(true, std::memory_order_release);
                    DaemonNoteRequestCancelled();
                    shouldExit = true;
                    if (const auto k_Body = EncodeStopResp(true))
                    {
                        if (const auto k_RespBytes = EncodeDaemonFrame(DaemonMsgType::StopResp, *k_Body))
                        {
                            (void)FdWriteExact(clientFd, k_RespBytes->data(), k_RespBytes->size(), 5000);
                        }
                    }
                }
                continue;
            }
            if (reqFrame.m_Type == DaemonMsgType::CompileReq)
            {
                DaemonCompileReq creq;
                if (DecodeCompileReq(reqFrame.m_Payload, creq) && creq.m_BuildId == options.m_BuildId)
                {
                    if (compileWorker.TryEnqueue(PendingCompile{clientFd, std::move(creq)}))
                    {
                        clientGuard.m_Fd = -1; // transferred to compile_thread
                    }
                }
                continue;
            }
        }
    }
    // Unlink and close listening socket before joining compile_thread so status sees stopped
    // immediately.
    if (StopRequestedFlag().load(std::memory_order_acquire))
    {
        DaemonNoteRequestCancelled();
    }
    if (listenGuard.m_Fd >= 0)
    {
        ::close(listenGuard.m_Fd);
        listenGuard.m_Fd = -1;
    }
    if (!listenGuard.m_Path.empty())
    {
        ::unlink(listenGuard.m_Path.c_str());
        listenGuard.m_Path.clear();
    }
    compileWorker.StopAndJoin();
    if (onEvict)
    {
        onEvict();
    }
    return 0;
#endif
}

} // namespace Agni
