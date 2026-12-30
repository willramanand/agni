#pragma once

#include "Daemon.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::DaemonInternal
{

auto CurrentUserIdentity() -> std::string;

#ifdef _WIN32

auto Utf16ToUtf8(std::wstring_view wide) -> std::string;
auto Utf8ToUtf16(std::string_view utf8) -> std::wstring;

auto CurrentUserSidWide() -> std::wstring;

struct WindowsProcessIdentity
{
    std::vector<unsigned char> m_SidBuf;
    PSID m_Sid = nullptr;
    DWORD m_IntegrityRid = 0;
    bool m_Elevated = false;
};

auto QueryProcessIdentity(HANDLE process, WindowsProcessIdentity& out) -> bool;
auto BuildOwnerOnlySd(PSECURITY_DESCRIPTOR& sdOut) -> bool;

auto PipeReadExactOverlapped(HANDLE pipe, void* dst, size_t len, DWORD timeoutMs) -> bool;
auto PipeWriteExactOverlapped(HANDLE pipe, const void* src, size_t len, DWORD timeoutMs) -> bool;
void PipeWaitClientCloseBounded(HANDLE pipe, DWORD timeoutMs);

auto PipeReadExactSync(HANDLE pipe, void* dst, size_t len) -> bool;
auto PipeWriteExactSync(HANDLE pipe, const void* src, size_t len) -> bool;

auto ReadFrameFromPipeSync(HANDLE pipe, DaemonFrame& out) -> bool;
auto ReadFrameFromPipeOverlapped(HANDLE pipe, DaemonFrame& out, DWORD timeoutMs) -> bool;

auto VerifyWindowsPipeServerIdentity(HANDLE pipe) -> bool;
auto VerifyWindowsPipeClientIdentity(HANDLE pipe) -> bool;

auto ConnectWindowsPipe(const std::wstring& pipeName, uint32_t timeoutMs, bool& notFoundOut) -> HANDLE;

auto QuoteWinArg(const std::wstring& arg) -> std::wstring;

#else // POSIX

auto EnsureSecureSocketDir(const std::filesystem::path& dir) -> bool;
auto VerifyPeerUid(int fd) -> bool;

auto FdReadExact(int fd, void* dst, size_t len, int timeoutMs) -> bool;
auto FdWriteExact(int fd, const void* src, size_t len, int timeoutMs = 0) -> bool;

auto ReadFrameFromFd(int fd, DaemonFrame& out, int timeoutMs) -> bool;

auto ConnectPosixSocket(const std::string& sockPath, uint32_t timeoutMs, bool& notFoundOut) -> int;

#endif

// Generic client RPC over the platform transport.
auto SendRpc(const std::string& endpointAddr, const std::string& encodedReq, DaemonFrame& respOut,
             uint32_t connectTimeoutMs, bool& notFoundOut) -> bool;

} // namespace Agni::DaemonInternal
