#include "daemon/Transport.hpp"

#include "daemon/WireProtocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/ucred.h>
#endif
#endif

namespace crux::daemon_internal {

namespace fs = std::filesystem;

#ifdef _WIN32
std::string utf16_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

std::wstring utf8_to_utf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), out.data(), needed) <= 0) {
        return {};
    }
    return out;
}

// Queries current process token user SID string (e.g. "S-1-5-21-...").
std::wstring current_user_sid_wide() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }
    struct Closer {
        HANDLE h;
        ~Closer() {
            if (h) {
                CloseHandle(h);
            }
        }
    } closer{token};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        return {};
    }
    std::vector<unsigned char> buffer(size);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        return {};
    }
    PSID sid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text) {
        return {};
    }
    std::wstring result(text);
    LocalFree(text);
    return result;
}

bool query_process_identity(HANDLE process, WindowsProcessIdentity& out) {
    out = WindowsProcessIdentity{};
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token) || !token) {
        return false;
    }
    struct TokenCloser {
        HANDLE h;
        ~TokenCloser() {
            if (h) {
                CloseHandle(h);
            }
        }
    } closer{token};

    // 1. User SID
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        return false;
    }
    out.sid_buf.resize(size);
    if (!GetTokenInformation(token, TokenUser, out.sid_buf.data(), size, &size)) {
        return false;
    }
    out.sid = reinterpret_cast<TOKEN_USER*>(out.sid_buf.data())->User.Sid;
    if (!out.sid || !IsValidSid(out.sid)) {
        return false;
    }

    // 2. Mandatory Integrity Level RID (e.g. Medium=8192, High=12288)
    DWORD il_size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &il_size);
    if (il_size == 0) {
        return false;
    }
    std::vector<unsigned char> il_buf(il_size);
    if (!GetTokenInformation(token, TokenIntegrityLevel, il_buf.data(), il_size, &il_size)) {
        return false;
    }
    PSID il_sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(il_buf.data())->Label.Sid;
    if (!il_sid || !IsValidSid(il_sid)) {
        return false;
    }
    const PUCHAR sub_count = GetSidSubAuthorityCount(il_sid);
    if (!sub_count || *sub_count == 0) {
        return false;
    }
    out.integrity_rid = *GetSidSubAuthority(il_sid, static_cast<DWORD>(*sub_count - 1));

    // 3. UAC Elevation flag
    TOKEN_ELEVATION elev{};
    DWORD elev_size = sizeof(elev);
    if (!GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &elev_size)) {
        return false;
    }
    out.elevated = (elev.TokenIsElevated != 0);
    return true;
}

// Builds an explicit owner-only SECURITY_DESCRIPTOR (protected DACL granting access strictly to
// the current user SID + explicit Mandatory Integrity Label matching this process's integrity RID
// with NO_WRITE_UP/NO_READ_UP/NO_EXECUTE_UP; never NULL default DACL). Caller frees via LocalFree.
bool build_owner_only_sd(PSECURITY_DESCRIPTOR& sd_out) {
    sd_out = nullptr;
    const std::wstring sid = current_user_sid_wide();
    WindowsProcessIdentity self_id;
    if (sid.empty() || !query_process_identity(GetCurrentProcess(), self_id)) {
        return false;
    }
    // Protected DACL (`D:P`) granting full access (`GA`) strictly to the current user, plus
    // Mandatory Integrity Label (`S:(ML;;NWNRNX;;;S-1-16-<rid>)`) enforced by the Windows kernel.
    const std::wstring sddl = L"O:" + sid + L"D:P(A;;GA;;;" + sid + L")S:(ML;;NWNRNX;;;S-1-16-" +
                              std::to_wstring(self_id.integrity_rid) + L")";
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                &sd_out, nullptr) != 0 &&
           sd_out != nullptr;
}

std::string current_user_identity() {
    return utf16_to_utf8(current_user_sid_wide());
}

// Overlapped exact read/write on a Windows Named Pipe handle (server side uses
// FILE_FLAG_OVERLAPPED).
bool pipe_read_exact_overlapped(HANDLE pipe, void* dst, size_t len, DWORD timeout_ms) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return false;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (got_total < len) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - got_total, 65536));
        DWORD n = 0;
        if (ReadFile(pipe, bytes + got_total, want, &n, &ov)) {
            if (n == 0) {
                return false;
            }
            got_total += n;
            continue;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const DWORD wait_rc =
            WaitForSingleObject(ev, static_cast<DWORD>(std::max<long long>(1, rem)));
        if (wait_rc != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0) {
            return false;
        }
        got_total += n;
    }
    return true;
}

bool pipe_write_exact_overlapped(HANDLE pipe, const void* src, size_t len, DWORD timeout_ms) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return false;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent_total < len) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - sent_total, 65536));
        DWORD n = 0;
        if (WriteFile(pipe, bytes + sent_total, want, &n, &ov)) {
            if (n == 0) {
                return false;
            }
            sent_total += n;
            continue;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const DWORD wait_rc =
            WaitForSingleObject(ev, static_cast<DWORD>(std::max<long long>(1, rem)));
        if (wait_rc != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0) {
            return false;
        }
        sent_total += n;
    }
    return true;
}

// Bounded wait for the client to finish draining the response and close its pipe handle so
// DisconnectNamedPipe never truncates unread buffered bytes AND a stalled client cannot hang.
void pipe_wait_client_close_bounded(HANDLE pipe, DWORD timeout_ms) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    char dummy = 0;
    DWORD n = 0;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (!ReadFile(pipe, &dummy, 1, &n, &ov) && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
        }
        (void)GetOverlappedResult(pipe, &ov, &n, TRUE);
    }
}

// Synchronous exact read/write for the client pipe handle.
bool pipe_read_exact_sync(HANDLE pipe, void* dst, size_t len) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    while (got_total < len) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - got_total, 65536));
        DWORD n = 0;
        if (!ReadFile(pipe, bytes + got_total, want, &n, nullptr) || n == 0) {
            return false;
        }
        got_total += n;
    }
    return true;
}

bool pipe_write_exact_sync(HANDLE pipe, const void* src, size_t len) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    while (sent_total < len) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - sent_total, 65536));
        DWORD n = 0;
        if (!WriteFile(pipe, bytes + sent_total, want, &n, nullptr) || n == 0) {
            return false;
        }
        sent_total += n;
    }
    return true;
}

bool read_frame_from_pipe_sync(HANDLE pipe, DaemonFrame& out) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!pipe_read_exact_sync(pipe, hdr.data(), hdr.size())) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 && !pipe_read_exact_sync(pipe, out.payload.data(), payload_len)) {
        out.payload.clear();
        return false;
    }
    return true;
}

bool read_frame_from_pipe_overlapped(HANDLE pipe, DaemonFrame& out, DWORD timeout_ms) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!pipe_read_exact_overlapped(pipe, hdr.data(), hdr.size(), timeout_ms)) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 &&
        !pipe_read_exact_overlapped(pipe, out.payload.data(), payload_len, timeout_ms)) {
        out.payload.clear();
        return false;
    }
    return true;
}

// Verifies that the named pipe kernel object is owned by the current user SID AND that the
// server process hosting the pipe runs under the exact same user SID, integrity level RID, and
// UAC elevation state (defends against pipe squatting and cross-elevation privilege confusion).
bool verify_windows_pipe_server_identity(HANDLE pipe) {
    WindowsProcessIdentity caller;
    if (!query_process_identity(GetCurrentProcess(), caller)) {
        return false;
    }

    // 1. Verify the pipe object's owner SID matches the caller.
    PSID owner_sid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD sec_rc = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                                         &owner_sid, nullptr, nullptr, nullptr, &sd);
    struct SdGuard {
        PSECURITY_DESCRIPTOR p;
        ~SdGuard() {
            if (p) {
                LocalFree(p);
            }
        }
    } sd_guard{sd};
    if (sec_rc != ERROR_SUCCESS || !owner_sid || !EqualSid(owner_sid, caller.sid)) {
        return false;
    }

    // 2. Verify the server process PID runs under the exact same user SID, integrity RID & UAC
    // state.
    ULONG server_pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &server_pid) || server_pid == 0) {
        return false;
    }
    HANDLE server_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server_pid);
    if (!server_proc) {
        return false;
    }
    struct ProcGuard {
        HANDLE h;
        ~ProcGuard() {
            if (h) {
                CloseHandle(h);
            }
        }
    } proc_guard{server_proc};
    WindowsProcessIdentity server;
    if (!query_process_identity(server_proc, server)) {
        return false;
    }
    return EqualSid(server.sid, caller.sid) != 0 && server.integrity_rid == caller.integrity_rid &&
           server.elevated == caller.elevated;
}

// Server-side counterpart: verifies the connected client process runs under the exact same user
// SID, integrity level RID, and UAC elevation state before reading any request bytes.
bool verify_windows_pipe_client_identity(HANDLE pipe) {
    WindowsProcessIdentity server;
    if (!query_process_identity(GetCurrentProcess(), server)) {
        return false;
    }
    ULONG client_pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid == 0) {
        return false;
    }
    HANDLE client_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client_pid);
    if (!client_proc) {
        return false;
    }
    struct ProcGuard {
        HANDLE h;
        ~ProcGuard() {
            if (h) {
                CloseHandle(h);
            }
        }
    } proc_guard{client_proc};
    WindowsProcessIdentity client;
    if (!query_process_identity(client_proc, client)) {
        return false;
    }
    return EqualSid(client.sid, server.sid) != 0 && client.integrity_rid == server.integrity_rid &&
           client.elevated == server.elevated;
}

// Opens a client handle to the daemon's named pipe, waiting up to `timeout_ms` if busy.
HANDLE connect_windows_pipe(const std::wstring& pipe_name, uint32_t timeout_ms,
                            bool& not_found_out) {
    not_found_out = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        HANDLE h =
            CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            if (!verify_windows_pipe_server_identity(h)) {
                CloseHandle(h);
                return INVALID_HANDLE_VALUE;
            }
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            return h;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            not_found_out = true;
            return INVALID_HANDLE_VALUE;
        }
        if (err != ERROR_PIPE_BUSY) {
            return INVALID_HANDLE_VALUE;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return INVALID_HANDLE_VALUE;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (!WaitNamedPipeW(pipe_name.c_str(), static_cast<DWORD>(std::max<long long>(1, rem)))) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) {
                not_found_out = true;
            }
            return INVALID_HANDLE_VALUE;
        }
    }
}

std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

#else // POSIX

std::string current_user_identity() {
    return std::to_string(static_cast<unsigned long long>(::geteuid()));
}

bool ensure_secure_socket_dir(const fs::path& dir) {
    if (dir.empty() || !dir.is_absolute()) {
        return false;
    }
    std::error_code ec;
    if (const auto parent = dir.parent_path(); !parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    const bool created = (::mkdir(dir.c_str(), 0700) == 0);
    if (!created && errno != EEXIST) {
        return false;
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        return false;
    }
    if ((st.st_mode & 0077) != 0) {
        // Never chmod a pre-existing directory (e.g., shared parent dir of a custom
        // AGNI_DAEMON_SOCKET): only tighten a directory we just created; refuse unsafe existing.
        if (!created) {
            return false;
        }
        if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 ||
            !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
            return false;
        }
    }
    return true;
}

bool verify_peer_uid(int fd) {
#if defined(__linux__)
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    return cred.uid == ::geteuid();
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    uid_t euid = static_cast<uid_t>(-1);
    gid_t egid = static_cast<gid_t>(-1);
    if (::getpeereid(fd, &euid, &egid) != 0) {
        return false;
    }
    return euid == ::geteuid();
#else
    (void)fd;
    return false;
#endif
}

bool fd_read_exact(int fd, void* dst, size_t len, int timeout_ms) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (got_total < len) {
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int prc = 0;
            do {
                prc = ::poll(&pfd, 1, rem);
            } while (prc < 0 && errno == EINTR);
            if (prc <= 0) {
                return false;
            }
        }
        ssize_t n = 0;
        do {
            n = ::read(fd, bytes + got_total, len - got_total);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return false;
        }
        got_total += static_cast<size_t>(n);
    }
    return true;
}

bool fd_write_exact(int fd, const void* src, size_t len, int timeout_ms) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent_total < len) {
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int prc = 0;
            do {
                prc = ::poll(&pfd, 1, rem);
            } while (prc < 0 && errno == EINTR);
            if (prc <= 0) {
                return false;
            }
        }
        ssize_t n = 0;
        do {
#ifdef MSG_NOSIGNAL
            n = ::send(fd, bytes + sent_total, len - sent_total, MSG_NOSIGNAL);
#else
            n = ::send(fd, bytes + sent_total, len - sent_total, 0);
#endif
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return false;
        }
        sent_total += static_cast<size_t>(n);
    }
    return true;
}

bool read_frame_from_fd(int fd, DaemonFrame& out, int timeout_ms) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!fd_read_exact(fd, hdr.data(), hdr.size(), timeout_ms)) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 && !fd_read_exact(fd, out.payload.data(), payload_len, timeout_ms)) {
        out.payload.clear();
        return false;
    }
    return true;
}

int connect_posix_socket(const std::string& sock_path, uint32_t timeout_ms, bool& not_found_out) {
    not_found_out = false;
    struct sockaddr_un addr{};
    if (sock_path.empty() || sock_path.size() >= sizeof(addr.sun_path)) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.data(), sock_path.size() + 1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return -1;
        }
        if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
#ifdef SO_NOSIGPIPE
            const int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (!verify_peer_uid(fd)) {
                ::close(fd);
                return -1;
            }
            return fd;
        }
        const int err = errno;
        ::close(fd);
        if (err == ENOENT || err == ECONNREFUSED) {
            not_found_out = true;
            return -1;
        }
        if (err != EAGAIN && err != EINTR) {
            return -1;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
#endif

// Generic client RPC over the platform transport.
bool send_rpc(const std::string& endpoint_addr, const std::string& encoded_req,
              DaemonFrame& resp_out, uint32_t connect_timeout_ms, bool& not_found_out) {
    not_found_out = false;
#ifdef _WIN32
    const std::wstring wide_pipe = utf8_to_utf16(endpoint_addr);
    HANDLE pipe = connect_windows_pipe(wide_pipe, connect_timeout_ms, not_found_out);
    if (pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    struct PipeGuard {
        HANDLE h;
        ~PipeGuard() {
            CloseHandle(h);
        }
    } guard{pipe};
    if (!pipe_write_exact_sync(pipe, encoded_req.data(), encoded_req.size())) {
        return false;
    }
    return read_frame_from_pipe_sync(pipe, resp_out);
#else
    int fd = connect_posix_socket(endpoint_addr, connect_timeout_ms, not_found_out);
    if (fd < 0) {
        return false;
    }
    struct FdGuard {
        int f;
        ~FdGuard() {
            ::close(f);
        }
    } guard{fd};
    if (!fd_write_exact(fd, encoded_req.data(), encoded_req.size())) {
        return false;
    }
    return read_frame_from_fd(fd, resp_out, 0);
#endif
}

} // namespace crux::daemon_internal
