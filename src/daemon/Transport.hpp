#pragma once

#include "daemon.hpp"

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

namespace Agni::daemon_internal {

std::string current_user_identity();

#ifdef _WIN32

std::string utf16_to_utf8(std::wstring_view wide);
std::wstring utf8_to_utf16(std::string_view utf8);

std::wstring current_user_sid_wide();

struct WindowsProcessIdentity {
    std::vector<unsigned char> sid_buf;
    PSID sid = nullptr;
    DWORD integrity_rid = 0;
    bool elevated = false;
};

bool query_process_identity(HANDLE process, WindowsProcessIdentity& out);
bool build_owner_only_sd(PSECURITY_DESCRIPTOR& sd_out);

bool pipe_read_exact_overlapped(HANDLE pipe, void* dst, size_t len, DWORD timeout_ms);
bool pipe_write_exact_overlapped(HANDLE pipe, const void* src, size_t len, DWORD timeout_ms);
void pipe_wait_client_close_bounded(HANDLE pipe, DWORD timeout_ms);

bool pipe_read_exact_sync(HANDLE pipe, void* dst, size_t len);
bool pipe_write_exact_sync(HANDLE pipe, const void* src, size_t len);

bool read_frame_from_pipe_sync(HANDLE pipe, DaemonFrame& out);
bool read_frame_from_pipe_overlapped(HANDLE pipe, DaemonFrame& out, DWORD timeout_ms);

bool verify_windows_pipe_server_identity(HANDLE pipe);
bool verify_windows_pipe_client_identity(HANDLE pipe);

HANDLE connect_windows_pipe(const std::wstring& pipe_name, uint32_t timeout_ms,
                            bool& not_found_out);

std::wstring quote_win_arg(const std::wstring& arg);

#else // POSIX

bool ensure_secure_socket_dir(const std::filesystem::path& dir);
bool verify_peer_uid(int fd);

bool fd_read_exact(int fd, void* dst, size_t len, int timeout_ms);
bool fd_write_exact(int fd, const void* src, size_t len, int timeout_ms = 0);

bool read_frame_from_fd(int fd, DaemonFrame& out, int timeout_ms);

int connect_posix_socket(const std::string& sock_path, uint32_t timeout_ms, bool& not_found_out);

#endif

// Generic client RPC over the platform transport.
bool send_rpc(const std::string& endpoint_addr, const std::string& encoded_req,
              DaemonFrame& resp_out, uint32_t connect_timeout_ms, bool& not_found_out);

} // namespace Agni::daemon_internal
