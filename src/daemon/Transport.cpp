#include "daemon/Transport.hpp"

#include "daemon/WireProtocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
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
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/ucred.h>
#endif
#endif

namespace Agni::DaemonInternal
{

namespace Fs = std::filesystem;

namespace
{

constexpr uint32_t k_DaemonControlRpcTimeoutMs = 1000U;

using SteadyClock = std::chrono::steady_clock;
using OptionalDeadline = std::optional<SteadyClock::time_point>;

auto MakeDeadline(uint32_t timeoutMs) -> OptionalDeadline
{
    if (timeoutMs == 0)
    {
        return std::nullopt;
    }
    return SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
}

auto ReadRpcRequestType(std::string_view encodedReq) -> std::optional<DaemonMsgType>
{
    if (encodedReq.size() < k_DaemonHeaderBytes ||
        std::memcmp(encodedReq.data(), k_DaemonMagic, sizeof(k_DaemonMagic)) != 0)
    {
        return std::nullopt;
    }
    WireReader r(encodedReq.substr(8, 12));
    uint32_t ver = 0;
    uint32_t typeRaw = 0;
    uint32_t payloadLen = 0;
    if (!r.ReadU32(ver) || !r.ReadU32(typeRaw) || !r.ReadU32(payloadLen) || ver != k_DaemonProtocolVersion ||
        !ValidMsgType(typeRaw))
    {
        return std::nullopt;
    }
    return static_cast<DaemonMsgType>(typeRaw);
}

auto RpcIoDeadline(std::string_view encodedReq, uint32_t connectTimeoutMs) -> OptionalDeadline
{
    const auto k_Type = ReadRpcRequestType(encodedReq);
    if (k_Type.has_value() && *k_Type == DaemonMsgType::CompileReq)
    {
        return std::nullopt;
    }
    const uint32_t k_TimeoutMs = std::max<uint32_t>(connectTimeoutMs, k_DaemonControlRpcTimeoutMs);
    return MakeDeadline(k_TimeoutMs);
}

} // namespace

#ifdef _WIN32
auto Utf16ToUtf8(std::wstring_view wide) -> std::string
{
    if (wide.empty())
    {
        return {};
    }
    const int k_Needed =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (k_Needed <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(k_Needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), k_Needed, nullptr, nullptr);
    return out;
}

auto Utf8ToUtf16(std::string_view utf8) -> std::wstring
{
    if (utf8.empty())
    {
        return {};
    }
    const int k_Needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (k_Needed <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(k_Needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), out.data(),
                            k_Needed) <= 0)
    {
        return {};
    }
    return out;
}

// Queries current process token user SID string (e.g. "S-1-5-21-...").
auto CurrentUserSidWide() -> std::wstring
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    {
        return {};
    }
    struct Closer
    {
        HANDLE m_H;
        ~Closer()
        {
            if (m_H)
            {
                CloseHandle(m_H);
            }
        }
    } const k_Closer{token};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0)
    {
        return {};
    }
    std::vector<unsigned char> buffer(size);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size))
    {
        return {};
    }
    TOKEN_USER tokenUser{};
    if (buffer.size() < sizeof(tokenUser))
    {
        return {};
    }
    std::memcpy(&tokenUser, buffer.data(), sizeof(tokenUser));
    PSID sid = tokenUser.User.Sid;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text)
    {
        return {};
    }
    std::wstring result(text);
    LocalFree(text);
    return result;
}

auto QueryProcessIdentity(HANDLE process, WindowsProcessIdentity& out) -> bool
{
    out = WindowsProcessIdentity{};
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token) || !token)
    {
        return false;
    }
    struct TokenCloser
    {
        HANDLE m_H;
        ~TokenCloser()
        {
            if (m_H)
            {
                CloseHandle(m_H);
            }
        }
    } const k_Closer{token};

    // 1. User SID
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0)
    {
        return false;
    }
    out.m_SidBuf.resize(size);
    if (!GetTokenInformation(token, TokenUser, out.m_SidBuf.data(), size, &size))
    {
        return false;
    }
    TOKEN_USER tokenUser{};
    if (out.m_SidBuf.size() < sizeof(tokenUser))
    {
        return false;
    }
    std::memcpy(&tokenUser, out.m_SidBuf.data(), sizeof(tokenUser));
    out.m_Sid = tokenUser.User.Sid;
    if (!out.m_Sid || !IsValidSid(out.m_Sid))
    {
        return false;
    }

    // 2. Mandatory Integrity Level RID (e.g. Medium=8192, High=12288)
    DWORD ilSize = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &ilSize);
    if (ilSize == 0)
    {
        return false;
    }
    std::vector<unsigned char> ilBuf(ilSize);
    if (!GetTokenInformation(token, TokenIntegrityLevel, ilBuf.data(), ilSize, &ilSize))
    {
        return false;
    }
    TOKEN_MANDATORY_LABEL label{};
    if (ilBuf.size() < sizeof(label))
    {
        return false;
    }
    std::memcpy(&label, ilBuf.data(), sizeof(label));
    PSID ilSid = label.Label.Sid;
    if (!ilSid || !IsValidSid(ilSid))
    {
        return false;
    }
    const PUCHAR k_SubCount = GetSidSubAuthorityCount(ilSid);
    if (!k_SubCount || *k_SubCount == 0)
    {
        return false;
    }
    out.m_IntegrityRid = *GetSidSubAuthority(ilSid, static_cast<DWORD>(*k_SubCount - 1));

    // 3. UAC Elevation flag
    TOKEN_ELEVATION elev{};
    DWORD elevSize = sizeof(elev);
    if (!GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &elevSize))
    {
        return false;
    }
    out.m_Elevated = (elev.TokenIsElevated != 0);
    return true;
}

// Builds an explicit owner-only SECURITY_DESCRIPTOR (protected DACL granting access strictly to
// the current user SID + explicit Mandatory Integrity Label matching this process's integrity RID
// with NO_WRITE_UP/NO_READ_UP/NO_EXECUTE_UP; never NULL default DACL). Caller frees via LocalFree.
auto BuildOwnerOnlySd(PSECURITY_DESCRIPTOR& sdOut) -> bool
{
    sdOut = nullptr;
    const std::wstring k_Sid = CurrentUserSidWide();
    WindowsProcessIdentity selfId;
    if (k_Sid.empty() || !QueryProcessIdentity(GetCurrentProcess(), selfId))
    {
        return false;
    }
    // Protected DACL (`D:P`) granting full access (`GA`) strictly to the current user, plus
    // Mandatory Integrity Label (`S:(ML;;NWNRNX;;;S-1-16-<rid>)`) enforced by the Windows kernel.
    const std::wstring k_Sddl = L"O:" + k_Sid + L"D:P(A;;GA;;;" + k_Sid + L")S:(ML;;NWNRNX;;;S-1-16-" +
                                std::to_wstring(selfId.m_IntegrityRid) + L")";
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(k_Sddl.c_str(), SDDL_REVISION_1, &sdOut, nullptr) !=
               0 &&
           sdOut != nullptr;
}

auto CurrentUserIdentity() -> std::string
{
    return Utf16ToUtf8(CurrentUserSidWide());
}

// Overlapped exact read/write on a Windows Named Pipe handle (server side uses
// FILE_FLAG_OVERLAPPED; client side opens with FILE_FLAG_OVERLAPPED).
namespace
{

auto RemainingWinTimeoutMs(const OptionalDeadline& deadline, DWORD& outMs) -> bool
{
    if (!deadline.has_value())
    {
        outMs = INFINITE;
        return true;
    }
    const auto k_Now = SteadyClock::now();
    if (k_Now >= *deadline)
    {
        outMs = 0;
        return false;
    }
    const auto k_Rem = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - k_Now).count();
    const auto k_MaxWait = static_cast<long long>(INFINITE - 1U);
    outMs = static_cast<DWORD>(std::clamp<long long>(k_Rem, 1, k_MaxWait));
    return true;
}

auto PipeReadExactOverlappedDeadline(HANDLE pipe, void* dst, size_t len, const OptionalDeadline& deadline) -> bool
{
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t gotTotal = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev)
    {
        return false;
    }
    struct EvGuard
    {
        HANDLE m_H;
        ~EvGuard()
        {
            CloseHandle(m_H);
        }
    } const k_Guard{ev};
    while (gotTotal < len)
    {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD k_Want = static_cast<DWORD>(std::min<size_t>(len - gotTotal, 65536));
        DWORD n = 0;
        if (ReadFile(pipe, bytes + gotTotal, k_Want, &n, &ov))
        {
            if (n == 0)
            {
                return false;
            }
            gotTotal += n;
            continue;
        }
        const DWORD k_Err = GetLastError();
        if (k_Err != ERROR_IO_PENDING)
        {
            return false;
        }
        DWORD waitMs = 0;
        if (!RemainingWinTimeoutMs(deadline, waitMs))
        {
            CancelIoEx(pipe, &ov);
            DWORD canceledN = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
            return false;
        }
        const DWORD k_WaitRc = WaitForSingleObject(ev, waitMs);
        if (k_WaitRc != WAIT_OBJECT_0)
        {
            CancelIoEx(pipe, &ov);
            DWORD canceledN = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0)
        {
            return false;
        }
        gotTotal += n;
    }
    return true;
}

auto PipeWriteExactOverlappedDeadline(HANDLE pipe, const void* src, size_t len, const OptionalDeadline& deadline)
    -> bool
{
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sentTotal = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev)
    {
        return false;
    }
    struct EvGuard
    {
        HANDLE m_H;
        ~EvGuard()
        {
            CloseHandle(m_H);
        }
    } const k_Guard{ev};
    while (sentTotal < len)
    {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD k_Want = static_cast<DWORD>(std::min<size_t>(len - sentTotal, 65536));
        DWORD n = 0;
        if (WriteFile(pipe, bytes + sentTotal, k_Want, &n, &ov))
        {
            if (n == 0)
            {
                return false;
            }
            sentTotal += n;
            continue;
        }
        const DWORD k_Err = GetLastError();
        if (k_Err != ERROR_IO_PENDING)
        {
            return false;
        }
        DWORD waitMs = 0;
        if (!RemainingWinTimeoutMs(deadline, waitMs))
        {
            CancelIoEx(pipe, &ov);
            DWORD canceledN = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
            return false;
        }
        const DWORD k_WaitRc = WaitForSingleObject(ev, waitMs);
        if (k_WaitRc != WAIT_OBJECT_0)
        {
            CancelIoEx(pipe, &ov);
            DWORD canceledN = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceledN, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0)
        {
            return false;
        }
        sentTotal += n;
    }
    return true;
}

auto ReadFrameFromPipeOverlappedDeadline(HANDLE pipe, DaemonFrame& out, const OptionalDeadline& deadline) -> bool
{
    std::array<char, k_DaemonHeaderBytes> hdr{};
    if (!PipeReadExactOverlappedDeadline(pipe, hdr.data(), hdr.size(), deadline))
    {
        return false;
    }
    if (std::memcmp(hdr.data(), k_DaemonMagic, sizeof(k_DaemonMagic)) != 0)
    {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0;
    uint32_t typeRaw = 0;
    uint32_t payloadLen = 0;
    if (!r.ReadU32(ver) || !r.ReadU32(typeRaw) || !r.ReadU32(payloadLen))
    {
        return false;
    }
    if (ver != k_DaemonProtocolVersion || !ValidMsgType(typeRaw) || payloadLen > k_DaemonMaxFrameBytes)
    {
        return false;
    }
    out.m_Version = ver;
    out.m_Type = static_cast<DaemonMsgType>(typeRaw);
    out.m_Payload.resize(payloadLen);
    if (payloadLen > 0 && !PipeReadExactOverlappedDeadline(pipe, out.m_Payload.data(), payloadLen, deadline))
    {
        out.m_Payload.clear();
        return false;
    }
    return true;
}

} // namespace

auto PipeReadExactOverlapped(HANDLE pipe, void* dst, size_t len, DWORD timeoutMs) -> bool
{
    return PipeReadExactOverlappedDeadline(pipe, dst, len, SteadyClock::now() + std::chrono::milliseconds(timeoutMs));
}

auto PipeWriteExactOverlapped(HANDLE pipe, const void* src, size_t len, DWORD timeoutMs) -> bool
{
    return PipeWriteExactOverlappedDeadline(pipe, src, len, SteadyClock::now() + std::chrono::milliseconds(timeoutMs));
}

// Bounded wait for the client to finish draining the response and close its pipe handle so
// DisconnectNamedPipe never truncates unread buffered bytes AND a stalled client cannot hang.
void PipeWaitClientCloseBounded(HANDLE pipe, DWORD timeoutMs)
{
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev)
    {
        return;
    }
    struct EvGuard
    {
        HANDLE m_H;
        ~EvGuard()
        {
            CloseHandle(m_H);
        }
    } const k_Guard{ev};
    char dummy = 0;
    DWORD n = 0;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (!ReadFile(pipe, &dummy, 1, &n, &ov) && GetLastError() == ERROR_IO_PENDING)
    {
        if (WaitForSingleObject(ev, timeoutMs) != WAIT_OBJECT_0)
        {
            CancelIoEx(pipe, &ov);
        }
        (void)GetOverlappedResult(pipe, &ov, &n, TRUE);
    }
}

// Synchronous exact read/write for the client pipe handle.
auto PipeReadExactSync(HANDLE pipe, void* dst, size_t len) -> bool
{
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t gotTotal = 0;
    while (gotTotal < len)
    {
        const DWORD k_Want = static_cast<DWORD>(std::min<size_t>(len - gotTotal, 65536));
        DWORD n = 0;
        if (!ReadFile(pipe, bytes + gotTotal, k_Want, &n, nullptr) || n == 0)
        {
            return false;
        }
        gotTotal += n;
    }
    return true;
}

auto PipeWriteExactSync(HANDLE pipe, const void* src, size_t len) -> bool
{
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sentTotal = 0;
    while (sentTotal < len)
    {
        const DWORD k_Want = static_cast<DWORD>(std::min<size_t>(len - sentTotal, 65536));
        DWORD n = 0;
        if (!WriteFile(pipe, bytes + sentTotal, k_Want, &n, nullptr) || n == 0)
        {
            return false;
        }
        sentTotal += n;
    }
    return true;
}

auto ReadFrameFromPipeSync(HANDLE pipe, DaemonFrame& out) -> bool
{
    std::array<char, k_DaemonHeaderBytes> hdr{};
    if (!PipeReadExactSync(pipe, hdr.data(), hdr.size()))
    {
        return false;
    }
    if (std::memcmp(hdr.data(), k_DaemonMagic, sizeof(k_DaemonMagic)) != 0)
    {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0;
    uint32_t typeRaw = 0;
    uint32_t payloadLen = 0;
    if (!r.ReadU32(ver) || !r.ReadU32(typeRaw) || !r.ReadU32(payloadLen))
    {
        return false;
    }
    if (ver != k_DaemonProtocolVersion || !ValidMsgType(typeRaw) || payloadLen > k_DaemonMaxFrameBytes)
    {
        return false;
    }
    out.m_Version = ver;
    out.m_Type = static_cast<DaemonMsgType>(typeRaw);
    out.m_Payload.resize(payloadLen);
    if (payloadLen > 0 && !PipeReadExactSync(pipe, out.m_Payload.data(), payloadLen))
    {
        out.m_Payload.clear();
        return false;
    }
    return true;
}

auto ReadFrameFromPipeOverlapped(HANDLE pipe, DaemonFrame& out, DWORD timeoutMs) -> bool
{
    return ReadFrameFromPipeOverlappedDeadline(pipe, out, SteadyClock::now() + std::chrono::milliseconds(timeoutMs));
}

// Verifies that the named pipe kernel object is owned by the current user SID AND that the
// server process hosting the pipe runs under the exact same user SID, integrity level RID, and
// UAC elevation state (defends against pipe squatting and cross-elevation privilege confusion).
auto VerifyWindowsPipeServerIdentity(HANDLE pipe) -> bool
{
    WindowsProcessIdentity caller;
    if (!QueryProcessIdentity(GetCurrentProcess(), caller))
    {
        return false;
    }

    // 1. Verify the pipe object's owner SID matches the caller.
    PSID ownerSid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD k_SecRc =
        GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &ownerSid, nullptr, nullptr, nullptr, &sd);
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
    if (k_SecRc != ERROR_SUCCESS || !ownerSid || !EqualSid(ownerSid, caller.m_Sid))
    {
        return false;
    }

    // 2. Verify the server process PID runs under the exact same user SID, integrity RID & UAC
    // state.
    ULONG serverPid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &serverPid) || serverPid == 0)
    {
        return false;
    }
    HANDLE serverProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, serverPid);
    if (!serverProc)
    {
        return false;
    }
    struct ProcGuard
    {
        HANDLE m_H;
        ~ProcGuard()
        {
            if (m_H)
            {
                CloseHandle(m_H);
            }
        }
    } const k_ProcGuard{serverProc};
    WindowsProcessIdentity server;
    if (!QueryProcessIdentity(serverProc, server))
    {
        return false;
    }
    return EqualSid(server.m_Sid, caller.m_Sid) != 0 && server.m_IntegrityRid == caller.m_IntegrityRid &&
           server.m_Elevated == caller.m_Elevated;
}

// Server-side counterpart: verifies the connected client process runs under the exact same user
// SID, integrity level RID, and UAC elevation state before reading any request bytes.
auto VerifyWindowsPipeClientIdentity(HANDLE pipe) -> bool
{
    WindowsProcessIdentity server;
    if (!QueryProcessIdentity(GetCurrentProcess(), server))
    {
        return false;
    }
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid == 0)
    {
        return false;
    }
    HANDLE clientProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (!clientProc)
    {
        return false;
    }
    struct ProcGuard
    {
        HANDLE m_H;
        ~ProcGuard()
        {
            if (m_H)
            {
                CloseHandle(m_H);
            }
        }
    } const k_ProcGuard{clientProc};
    WindowsProcessIdentity client;
    if (!QueryProcessIdentity(clientProc, client))
    {
        return false;
    }
    return EqualSid(client.m_Sid, server.m_Sid) != 0 && client.m_IntegrityRid == server.m_IntegrityRid &&
           client.m_Elevated == server.m_Elevated;
}

// Opens a client handle to the daemon's named pipe, waiting up to `timeout_ms` if busy.
auto ConnectWindowsPipe(const std::wstring& pipeName, uint32_t timeoutMs, bool& notFoundOut) -> HANDLE
{
    notFoundOut = false;
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        HANDLE h = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION | FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            if (!VerifyWindowsPipeServerIdentity(h))
            {
                CloseHandle(h);
                return INVALID_HANDLE_VALUE;
            }
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            return h;
        }
        const DWORD k_Err = GetLastError();
        if (k_Err == ERROR_FILE_NOT_FOUND)
        {
            notFoundOut = true;
            return INVALID_HANDLE_VALUE;
        }
        if (k_Err != ERROR_PIPE_BUSY)
        {
            return INVALID_HANDLE_VALUE;
        }
        const auto k_Now = std::chrono::steady_clock::now();
        if (k_Now >= k_Deadline)
        {
            return INVALID_HANDLE_VALUE;
        }
        const auto k_Rem = std::chrono::duration_cast<std::chrono::milliseconds>(k_Deadline - k_Now).count();
        if (!WaitNamedPipeW(pipeName.c_str(), static_cast<DWORD>(std::max<long long>(1, k_Rem))))
        {
            if (GetLastError() == ERROR_FILE_NOT_FOUND)
            {
                notFoundOut = true;
            }
            return INVALID_HANDLE_VALUE;
        }
    }
}

auto QuoteWinArg(const std::wstring& arg) -> std::wstring
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
    {
        return arg;
    }
    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it)
    {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\')
        {
            ++it;
            ++backslashes;
        }
        if (it == arg.end())
        {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"')
        {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        }
        else
        {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

#else // POSIX

auto CurrentUserIdentity() -> std::string
{
    return std::to_string(static_cast<unsigned long long>(::geteuid()));
}

auto EnsureSecureSocketDir(const Fs::path& dir) -> bool
{
    if (dir.empty() || !dir.is_absolute())
    {
        return false;
    }
    std::error_code ec;
    if (const auto k_Parent = dir.parent_path(); !k_Parent.empty())
    {
        Fs::create_directories(k_Parent, ec);
        if (ec)
        {
            return false;
        }
    }
    const bool k_Created = (::mkdir(dir.c_str(), 0700) == 0);
    if (!k_Created && errno != EEXIST)
    {
        return false;
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
    {
        return false;
    }
    if ((st.st_mode & 0077U) != 0)
    {
        // Never chmod a pre-existing directory (e.g., shared parent dir of a custom
        // AGNI_DAEMON_SOCKET): only tighten a directory we just created; refuse unsafe existing.
        if (!k_Created)
        {
            return false;
        }
        if (::chmod(dir.c_str(), 0700U) != 0 || ::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
            st.st_uid != ::geteuid() || (st.st_mode & 0077U) != 0)
        {
            return false;
        }
    }
    return true;
}

auto VerifyPeerUid(int fd) -> bool
{
#if defined(__linux__)
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
    {
        return false;
    }
    return cred.uid == ::geteuid();
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    uid_t euid = static_cast<uid_t>(-1);
    gid_t egid = static_cast<gid_t>(-1);
    if (::getpeereid(fd, &euid, &egid) != 0)
    {
        return false;
    }
    return euid == ::geteuid();
#else
    (void)fd;
    return false;
#endif
}

namespace
{

#if !defined(MSG_DONTWAIT) || !defined(SOCK_NONBLOCK)
auto SetFdNonBlocking(int fd, bool nonBlocking, bool* prevNonBlocking = nullptr) -> bool
{
    const int k_Flags = ::fcntl(fd, F_GETFL, 0);
    if (k_Flags < 0)
    {
        return false;
    }
    const bool k_WasNonBlocking = (k_Flags & O_NONBLOCK) != 0;
    if (prevNonBlocking != nullptr)
    {
        *prevNonBlocking = k_WasNonBlocking;
    }
    if (k_WasNonBlocking == nonBlocking)
    {
        return true;
    }
    const int k_NewFlags = nonBlocking ? (k_Flags | O_NONBLOCK) : (k_Flags & ~O_NONBLOCK);
    return ::fcntl(fd, F_SETFL, k_NewFlags) == 0;
}
#endif

auto RemainingPollTimeoutMs(const OptionalDeadline& deadline, int& outMs) -> bool
{
    if (!deadline.has_value())
    {
        outMs = -1;
        return true;
    }
    const auto k_Now = SteadyClock::now();
    if (k_Now >= *deadline)
    {
        outMs = 0;
        return false;
    }
    const auto k_Rem = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - k_Now).count();
    const auto k_MaxPoll = static_cast<long long>(std::numeric_limits<int>::max());
    outMs = static_cast<int>(std::clamp<long long>(k_Rem, 1, k_MaxPoll));
    return true;
}

auto WaitFdReady(int fd, short events, const OptionalDeadline& deadline, short* reventsOut = nullptr) -> bool
{
    for (;;)
    {
        int pollMs = -1;
        if (!RemainingPollTimeoutMs(deadline, pollMs))
        {
            return false;
        }
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = events;
        const int k_Prc = ::poll(&pfd, 1, pollMs);
        if (k_Prc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (k_Prc == 0)
        {
            return false;
        }
        if ((static_cast<unsigned>(pfd.revents) & static_cast<unsigned>(POLLNVAL)) != 0U)
        {
            return false;
        }
        if (reventsOut != nullptr)
        {
            *reventsOut = pfd.revents;
        }
        return true;
    }
}

auto FdReadExactDeadline(int fd, void* dst, size_t len, const OptionalDeadline& deadline) -> bool
{
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t gotTotal = 0;
    while (gotTotal < len)
    {
        if (deadline.has_value())
        {
            short revents = 0;
            if (!WaitFdReady(fd, POLLIN, deadline, &revents))
            {
                return false;
            }
            if ((static_cast<unsigned>(revents) & (static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                                                   static_cast<unsigned>(POLLERR))) == 0U)
            {
                return false;
            }
        }
        const ssize_t k_N = ::read(fd, bytes + gotTotal, len - gotTotal);
        if (k_N > 0)
        {
            gotTotal += static_cast<size_t>(k_N);
            continue;
        }
        if (k_N == 0)
        {
            return false;
        }
        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            if (!deadline.has_value() && !WaitFdReady(fd, POLLIN, deadline))
            {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

auto FdWriteExactDeadline(int fd, const void* src, size_t len, const OptionalDeadline& deadline) -> bool
{
    if (len == 0)
    {
        return true;
    }
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sentTotal = 0;
    unsigned sendFlags = 0U;
#ifdef MSG_NOSIGNAL
    sendFlags |= static_cast<unsigned>(MSG_NOSIGNAL);
#endif
#ifdef MSG_DONTWAIT
    sendFlags |= static_cast<unsigned>(MSG_DONTWAIT);
#else
    bool prevNonBlocking = false;
    if (!SetFdNonBlocking(fd, true, &prevNonBlocking))
    {
        return false;
    }
    struct RestoreFlagsGuard
    {
        int m_Fd;
        bool m_Prev;
        ~RestoreFlagsGuard()
        {
            (void)SetFdNonBlocking(m_Fd, m_Prev);
        }
    } const k_RestoreGuard{fd, prevNonBlocking};
#endif
    while (sentTotal < len)
    {
        if (deadline.has_value() && SteadyClock::now() >= *deadline)
        {
            return false;
        }
        const ssize_t k_N = ::send(fd, bytes + sentTotal, len - sentTotal, static_cast<int>(sendFlags));
        if (k_N > 0)
        {
            sentTotal += static_cast<size_t>(k_N);
            continue;
        }
        if (k_N == 0)
        {
            return false;
        }
        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            short revents = 0;
            if (!WaitFdReady(fd, POLLOUT, deadline, &revents))
            {
                return false;
            }
            if ((static_cast<unsigned>(revents) & static_cast<unsigned>(POLLOUT)) == 0U &&
                (static_cast<unsigned>(revents) & (static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLHUP))) !=
                    0U)
            {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

auto ReadFrameFromFdDeadline(int fd, DaemonFrame& out, const OptionalDeadline& deadline) -> bool
{
    std::array<char, k_DaemonHeaderBytes> hdr{};
    if (!FdReadExactDeadline(fd, hdr.data(), hdr.size(), deadline))
    {
        return false;
    }
    if (std::memcmp(hdr.data(), k_DaemonMagic, sizeof(k_DaemonMagic)) != 0)
    {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0;
    uint32_t typeRaw = 0;
    uint32_t payloadLen = 0;
    if (!r.ReadU32(ver) || !r.ReadU32(typeRaw) || !r.ReadU32(payloadLen))
    {
        return false;
    }
    if (ver != k_DaemonProtocolVersion || !ValidMsgType(typeRaw) || payloadLen > k_DaemonMaxFrameBytes)
    {
        return false;
    }
    out.m_Version = ver;
    out.m_Type = static_cast<DaemonMsgType>(typeRaw);
    out.m_Payload.resize(payloadLen);
    if (payloadLen > 0 && !FdReadExactDeadline(fd, out.m_Payload.data(), payloadLen, deadline))
    {
        out.m_Payload.clear();
        return false;
    }
    return true;
}

} // namespace

auto FdReadExact(int fd, void* dst, size_t len, int timeoutMs) -> bool
{
    const OptionalDeadline k_Deadline =
        timeoutMs > 0 ? OptionalDeadline(SteadyClock::now() + std::chrono::milliseconds(timeoutMs)) : std::nullopt;
    return FdReadExactDeadline(fd, dst, len, k_Deadline);
}

auto FdWriteExact(int fd, const void* src, size_t len, int timeoutMs) -> bool
{
    const OptionalDeadline k_Deadline =
        timeoutMs > 0 ? OptionalDeadline(SteadyClock::now() + std::chrono::milliseconds(timeoutMs)) : std::nullopt;
    return FdWriteExactDeadline(fd, src, len, k_Deadline);
}

auto ReadFrameFromFd(int fd, DaemonFrame& out, int timeoutMs) -> bool
{
    const OptionalDeadline k_Deadline =
        timeoutMs > 0 ? OptionalDeadline(SteadyClock::now() + std::chrono::milliseconds(timeoutMs)) : std::nullopt;
    return ReadFrameFromFdDeadline(fd, out, k_Deadline);
}

auto ConnectPosixSocket(const std::string& sockPath, uint32_t timeoutMs, bool& notFoundOut) -> int
{
    notFoundOut = false;
    struct sockaddr_un addr{};
    if (sockPath.empty() || sockPath.size() >= sizeof(addr.sun_path))
    {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sockPath.data(), sockPath.size() + 1);
    const auto k_Deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        unsigned sockFlags = static_cast<unsigned>(SOCK_STREAM);
#ifdef SOCK_CLOEXEC
        sockFlags |= static_cast<unsigned>(SOCK_CLOEXEC);
#endif
#ifdef SOCK_NONBLOCK
        sockFlags |= static_cast<unsigned>(SOCK_NONBLOCK);
#endif
        const int k_Fd = ::socket(AF_UNIX, static_cast<int>(sockFlags), 0);
        if (k_Fd < 0)
        {
            return -1;
        }
#ifndef SOCK_CLOEXEC
        const int k_FdFlags = ::fcntl(k_Fd, F_GETFD, 0);
        if (k_FdFlags < 0 ||
            ::fcntl(k_Fd, F_SETFD,
                    static_cast<int>(static_cast<unsigned>(k_FdFlags) | static_cast<unsigned>(FD_CLOEXEC))) != 0)
        {
            ::close(k_Fd);
            return -1;
        }
#endif
#ifndef SOCK_NONBLOCK
        if (!SetFdNonBlocking(k_Fd, true))
        {
            ::close(k_Fd);
            return -1;
        }
#endif
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        int rc = ::connect(k_Fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr));
        int connectErr = (rc == 0) ? 0 : errno;
        if (rc != 0 && (connectErr == EINPROGRESS || connectErr == EALREADY || connectErr == EINTR))
        {
            short revents = 0;
            if (!WaitFdReady(k_Fd, POLLOUT, k_Deadline, &revents))
            {
                ::close(k_Fd);
                return -1;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (::getsockopt(k_Fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) != 0)
            {
                ::close(k_Fd);
                return -1;
            }
            if (soErr == 0)
            {
                rc = 0;
                connectErr = 0;
            }
            else
            {
                connectErr = soErr;
            }
        }
        if (rc == 0)
        {
#ifdef SO_NOSIGPIPE
            const int k_One = 1;
            (void)::setsockopt(k_Fd, SOL_SOCKET, SO_NOSIGPIPE, &k_One, sizeof(k_One));
#endif
            if (!VerifyPeerUid(k_Fd))
            {
                ::close(k_Fd);
                return -1;
            }
            return k_Fd;
        }
        ::close(k_Fd);
        if (connectErr == ENOENT || connectErr == ECONNREFUSED)
        {
            notFoundOut = true;
            return -1;
        }
        if (connectErr != EAGAIN && connectErr != EINTR)
        {
            return -1;
        }
        const auto k_Now = SteadyClock::now();
        if (k_Now >= k_Deadline)
        {
            return -1;
        }
        const auto k_Rem = k_Deadline - k_Now;
        const auto k_SleepDur = std::min<SteadyClock::duration>(std::chrono::milliseconds(10), k_Rem);
        std::this_thread::sleep_for(k_SleepDur);
    }
}
#endif

// Generic client RPC over the platform transport.
auto SendRpc(const std::string& endpointAddr, const std::string& encodedReq, DaemonFrame& respOut,
             uint32_t connectTimeoutMs, bool& notFoundOut) -> bool
{
    notFoundOut = false;
    const OptionalDeadline k_IoDeadline = RpcIoDeadline(encodedReq, connectTimeoutMs);
#ifdef _WIN32
    const std::wstring k_WidePipe = Utf8ToUtf16(endpointAddr);
    HANDLE pipe = ConnectWindowsPipe(k_WidePipe, connectTimeoutMs, notFoundOut);
    if (pipe == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    struct PipeGuard
    {
        HANDLE m_H;
        ~PipeGuard()
        {
            CloseHandle(m_H);
        }
    } const k_Guard{pipe};
    if (!PipeWriteExactOverlappedDeadline(pipe, encodedReq.data(), encodedReq.size(), k_IoDeadline))
    {
        return false;
    }
    return ReadFrameFromPipeOverlappedDeadline(pipe, respOut, k_IoDeadline);
#else
    const int k_Fd = ConnectPosixSocket(endpointAddr, connectTimeoutMs, notFoundOut);
    if (k_Fd < 0)
    {
        return false;
    }
    struct FdGuard
    {
        int m_Fd;
        ~FdGuard()
        {
            ::close(m_Fd);
        }
    } const k_Guard{k_Fd};
    if (!FdWriteExactDeadline(k_Fd, encodedReq.data(), encodedReq.size(), k_IoDeadline))
    {
        return false;
    }
    return ReadFrameFromFdDeadline(k_Fd, respOut, k_IoDeadline);
#endif
}

} // namespace Agni::DaemonInternal
