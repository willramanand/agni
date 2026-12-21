#include "daemon.hpp"
#include "daemon/CompileWorker.hpp"
#include "daemon/ServerSpawn.hpp"
#include "daemon/Transport.hpp"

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

namespace Agni {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_stop_requested{false};

#ifdef _WIN32
std::atomic<HANDLE> g_stop_event{nullptr};

BOOL WINAPI daemon_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
            SetEvent(ev);
        }
        return TRUE;
    }
    return FALSE;
}

void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
    if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
        SetEvent(ev);
    }
}
#else
void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}
#endif

using daemon_internal::CompileWorker;
using daemon_internal::CompileWorkerContext;
using daemon_internal::daemon_neutral_working_dir;
using daemon_internal::PendingCompile;
#ifdef _WIN32
using daemon_internal::build_owner_only_sd;
using daemon_internal::pipe_wait_client_close_bounded;
using daemon_internal::pipe_write_exact_overlapped;
using daemon_internal::read_frame_from_pipe_overlapped;
using daemon_internal::utf8_to_utf16;
using daemon_internal::verify_windows_pipe_client_identity;
#else
using daemon_internal::ensure_secure_socket_dir;
using daemon_internal::fd_write_exact;
using daemon_internal::read_frame_from_fd;
using daemon_internal::verify_peer_uid;
#endif

} // namespace

// --- Server loop (`agni --daemon-serve`) ---

int daemon_serve(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& on_evict, const DaemonCacheCountCallback& cache_count) {
    const std::string endpoint_addr =
        daemon_endpoint_address(options.build_id, options.compiler_exe, options.pool_slot);
    if (endpoint_addr.empty()) {
        std::fprintf(stderr, "%s: daemon: cannot determine local IPC endpoint\n",
                     std::string(k_ToolName).c_str());
        return 1;
    }

    // Move to a neutral system working directory so an idle resident daemon never locks a
    // caller's project or temp directory on Windows or POSIX.
    if (const fs::path neutral_dir = daemon_neutral_working_dir(options.compiler_exe);
        !neutral_dir.empty()) {
        std::error_code cwd_ec;
        fs::current_path(neutral_dir, cwd_ec);
    }

    // Apply low background scheduling priority (BelowNormal + EcoQoS opt-out on Windows) so a
    // resident daemon never interferes with foreground interactive apps.
    SetProcessPriority(ResolveProcessPriority(""));
    daemon_set_server_process(true);
    g_stop_requested.store(false, std::memory_order_release);

    struct ServerReset {
        ~ServerReset() {
            daemon_set_server_process(false);
        }
    } server_reset;

    const auto started = std::chrono::steady_clock::now();
    auto elapsed_since_start_ms = [&]() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - started)
            .count();
    };
    std::atomic<int64_t> last_activity_ms{0};
    std::atomic<uint64_t> requests_served{0};
    std::atomic<uint32_t> inflight_compiles{0};

    auto make_status = [&]() -> DaemonStatus {
        DaemonStatus s;
#ifdef _WIN32
        s.pid = static_cast<uint64_t>(_getpid());
#else
        s.pid = static_cast<uint64_t>(::getpid());
#endif
        s.uptime_secs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                  std::chrono::steady_clock::now() - started)
                                                  .count());
        s.requests_served = requests_served.load(std::memory_order_acquire);
        s.rss_mib = daemon_current_rss_mib();
        s.cache_entries = cache_count ? cache_count() : 0;
        s.daemon_snapshot_mem_hit = DaemonSnapshotMemHitCount();
        s.build_id = options.build_id;
        s.endpoint = endpoint_addr;
        return s;
    };

    auto check_rss_guardrail = [&]() -> bool {
        if (options.max_rss_mib == 0) {
            return false;
        }
        if (daemon_current_rss_mib() <= options.max_rss_mib) {
            return false;
        }
        if (on_evict) {
            on_evict();
        }
        // Re-check after evicting in-memory caches: if still over cap, exit cleanly so the next
        // request spawns a fresh daemon.
        return daemon_current_rss_mib() > options.max_rss_mib;
    };

    CompileWorkerContext worker_ctx{
        handler,
        cache_count,
        check_rss_guardrail,
        started,
        last_activity_ms,
        requests_served,
        inflight_compiles,
        g_stop_requested,
#ifdef _WIN32
        g_stop_event,
#endif
    };

#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!build_owner_only_sd(sd)) {
        std::fprintf(stderr, "%s: daemon: failed to build owner-only security descriptor\n",
                     std::string(k_ToolName).c_str());
        return 1;
    }
    struct SdGuard {
        PSECURITY_DESCRIPTOR p;
        ~SdGuard() {
            if (p) {
                LocalFree(p);
            }
        }
    } sd_guard{sd};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    constexpr DWORD kMaxPipeInstances = 16;
    const std::wstring wide_pipe = utf8_to_utf16(endpoint_addr);
    auto create_pipe_instance = [&](bool first) -> HANDLE {
        const DWORD open_mode =
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        return CreateNamedPipeW(wide_pipe.c_str(), open_mode,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                    PIPE_REJECT_REMOTE_CLIENTS,
                                kMaxPipeInstances, 65536, 65536, 0, &sa);
    };

    HANDLE pipe = create_pipe_instance(true);
    if (pipe == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_PIPE_BUSY) {
            // Another daemon already owns this endpoint: exit cleanly.
            return 0;
        }
        std::fprintf(stderr, "%s: daemon: CreateNamedPipeW failed (error %lu)\n",
                     std::string(k_ToolName).c_str(), static_cast<unsigned long>(err));
        return 1;
    }
    struct PipeGuard {
        HANDLE h;
        ~PipeGuard() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } pipe_guard{pipe};

    HANDLE connect_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connect_ev || !stop_ev) {
        if (connect_ev) {
            CloseHandle(connect_ev);
        }
        if (stop_ev) {
            CloseHandle(stop_ev);
        }
        return 1;
    }
    g_stop_event.store(stop_ev, std::memory_order_release);
    SetConsoleCtrlHandler(daemon_ctrl_handler, TRUE);
    std::signal(SIGINT, daemon_signal_handler);
    std::signal(SIGTERM, daemon_signal_handler);
    struct WinCleanup {
        HANDLE c, s;
        ~WinCleanup() {
            SetConsoleCtrlHandler(daemon_ctrl_handler, FALSE);
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            g_stop_event.store(nullptr, std::memory_order_release);
            CloseHandle(c);
            CloseHandle(s);
        }
    } win_cleanup{connect_ev, stop_ev};
    // Spawn worker AFTER WinCleanup so exception unwind always joins compile_thread before
    // closing stop_ev/connect_ev or the listening pipe handle.
    CompileWorker compile_worker(worker_ctx);
    compile_worker.start();

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        ResetEvent(connect_ev);
        OVERLAPPED ov{};
        ov.hEvent = connect_ev;
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov)) {
            connected = true;
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {connect_ev, stop_ev};
                for (;;) {
                    const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, 250);
                    if (rc == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != 0;
                        break;
                    }
                    if (rc == WAIT_OBJECT_0 + 1 ||
                        g_stop_requested.load(std::memory_order_acquire)) {
                        CancelIoEx(pipe, &ov);
                        DWORD canceled_n = 0;
                        (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                        should_exit = true;
                        break;
                    }
                    if (rc == WAIT_TIMEOUT) {
                        if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                            const int64_t now_ms = elapsed_since_start_ms();
                            const int64_t last_ms =
                                last_activity_ms.load(std::memory_order_acquire);
                            if (now_ms >= last_ms &&
                                static_cast<uint64_t>((now_ms - last_ms) / 1000) >=
                                    options.idle_timeout_secs) {
                                CancelIoEx(pipe, &ov);
                                DWORD canceled_n = 0;
                                (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                                should_exit = true;
                                break;
                            }
                        }
                        continue;
                    }
                    CancelIoEx(pipe, &ov);
                    DWORD canceled_n = 0;
                    (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                    should_exit = true;
                    break;
                }
            } else {
                break;
            }
        }

        if (!connected || should_exit) {
            break;
        }

        // Reject any client with a mismatched user SID, integrity level RID, or UAC elevation.
        if (!verify_windows_pipe_client_identity(pipe)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        DaemonFrame req_frame;
        if (read_frame_from_pipe_overlapped(pipe, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                bool queued = false;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    if (compile_worker.can_enqueue()) {
                        HANDLE next_pipe = create_pipe_instance(false);
                        if (next_pipe != INVALID_HANDLE_VALUE) {
                            struct NextPipeGuard {
                                HANDLE h;
                                ~NextPipeGuard() {
                                    if (h != INVALID_HANDLE_VALUE) {
                                        CloseHandle(h);
                                    }
                                }
                            } next_pipe_guard{next_pipe};
                            if (compile_worker.try_enqueue(PendingCompile{pipe, std::move(creq)})) {
                                pipe = next_pipe_guard.h;
                                next_pipe_guard.h = INVALID_HANDLE_VALUE;
                                pipe_guard.h = pipe;
                                queued = true;
                            }
                        }
                    }
                }
                if (!queued) {
                    DisconnectNamedPipe(pipe);
                }
                continue;
            }
        }
        DisconnectNamedPipe(pipe);
    }
    // Close the listening pipe handle before joining compile_thread so the endpoint disappears
    // promptly on StopReq.
    if (pipe_guard.h != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_guard.h);
        pipe_guard.h = INVALID_HANDLE_VALUE;
    }
    compile_worker.stop_and_join();
    if (on_evict) {
        on_evict();
    }
    return 0;
#else
    const fs::path sock_path(endpoint_addr);
    if (!ensure_secure_socket_dir(sock_path.parent_path())) {
        std::fprintf(stderr, "%s: daemon: cannot secure socket directory %s\n",
                     std::string(k_ToolName).c_str(), sock_path.parent_path().c_str());
        return 1;
    }
    struct sockaddr_un addr{};
    if (endpoint_addr.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "%s: daemon: socket path exceeds sun_path limit\n",
                     std::string(k_ToolName).c_str());
        return 1;
    }

    // Exclusive lockfile guarantees single daemon instance per endpoint and safe stale unlink.
    const fs::path lock_path = sock_path.string() + ".lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) {
        return 1;
    }
    struct LockGuard {
        int fd;
        ~LockGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } lock_guard{lock_fd};
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        // Another daemon already holds this endpoint: exit cleanly.
        return 0;
    }

    {
        struct stat existing{};
        if (::lstat(endpoint_addr.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                return 1;
            }
            if (::unlink(endpoint_addr.c_str()) != 0) {
                return 1;
            }
        } else if (errno != ENOENT) {
            return 1;
        }
    }
    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        return 1;
    }
    struct ListenGuard {
        int fd;
        std::string path;
        ~ListenGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
            if (!path.empty()) {
                ::unlink(path.c_str());
            }
        }
    } listen_guard{listen_fd, endpoint_addr};

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, endpoint_addr.data(), endpoint_addr.size() + 1);
    const mode_t old_umask = ::umask(0077);
    const int bind_rc = ::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::umask(old_umask);
    if (bind_rc != 0) {
        return 1;
    }
    if (::chmod(endpoint_addr.c_str(), 0600) != 0 || ::listen(listen_fd, 16) != 0) {
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    // Spawn worker AFTER LockGuard and ListenGuard so exception unwind always joins
    // compile_thread before unlinking the socket or unlocking the lockfile.
    CompileWorker compile_worker(worker_ctx);
    compile_worker.start();

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, 250);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                const int64_t now_ms = elapsed_since_start_ms();
                const int64_t last_ms = last_activity_ms.load(std::memory_order_acquire);
                if (now_ms >= last_ms &&
                    static_cast<uint64_t>((now_ms - last_ms) / 1000) >= options.idle_timeout_secs) {
                    break;
                }
            }
            continue;
        }
        int client_fd = -1;
#ifdef __linux__
        client_fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
        client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd >= 0) {
            (void)::fcntl(client_fd, F_SETFD, FD_CLOEXEC);
        }
#endif
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            break;
        }
        struct ClientGuard {
            int fd;
            ~ClientGuard() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } client_guard{client_fd};

        // Strictly verify peer UID matches current user before reading a single byte.
        if (!verify_peer_uid(client_fd)) {
            continue;
        }
#ifdef SO_NOSIGPIPE
        {
            const int one = 1;
            (void)::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        DaemonFrame req_frame;
        if (read_frame_from_fd(client_fd, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    if (compile_worker.try_enqueue(PendingCompile{client_fd, std::move(creq)})) {
                        client_guard.fd = -1; // transferred to compile_thread
                    }
                }
                continue;
            }
        }
    }
    // Unlink and close listening socket before joining compile_thread so status sees stopped
    // immediately.
    if (listen_guard.fd >= 0) {
        ::close(listen_guard.fd);
        listen_guard.fd = -1;
    }
    if (!listen_guard.path.empty()) {
        ::unlink(listen_guard.path.c_str());
        listen_guard.path.clear();
    }
    compile_worker.stop_and_join();
    if (on_evict) {
        on_evict();
    }
    return 0;
#endif
}

} // namespace Agni
