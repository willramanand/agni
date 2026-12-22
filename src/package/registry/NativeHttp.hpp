#pragma once

#include "package/Error.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Project::RegistryInternal
{

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct NativeHttpResponse
{
    int m_Status = 0;
    std::vector<uint8_t> m_Body;
    std::map<std::string, std::string> m_Headers; // lowercased header names
};

struct NativeHttpRequest
{
    std::string m_Method;
    std::string m_Url;
    std::vector<std::pair<std::string, std::string>> m_Headers;
    const std::vector<uint8_t>* m_Body = nullptr;
    size_t m_MaxDownloadBytes = size_t{10} * 1024 * 1024;
    unsigned m_ConnectTimeoutMs = 15 * 1000;
    unsigned m_TotalTimeoutMs = 120 * 1000;
    int m_MaxRedirects = 3;
    bool m_AllowHttpLoopback = false; // permits http://127.0.0.1, http://localhost, http://[::1]
    bool m_FollowRedirects = true;
    // When non-empty, stream final non-redirect response body directly to this file.
    std::filesystem::path m_OutputPath;
};

// Returns true when an explicit curl override env var (AGNI_CURL or CRUX_CURL) is set and non-empty.
auto HasExplicitCurlOverride() -> bool;

// Returns true when the native persistent HTTP transport is available on this platform.
auto NativeHttpAvailable() -> bool;

// Executes an HTTP request through the process-scoped persistent connection pool.
// Windows: WinHTTP with HTTP/2, gzip/deflate decompression, per-(scheme, host, port) HINTERNET cache.
// POSIX: dynamically loaded libcurl (dlopen) with persistent CURL* handle reuse (curl_easy_reset).
// Error codes: "PKG0001" = invalid/insecure URL or header, "PKG0007" = size limit exceeded,
// "PKG0002" = transport or local I/O error.
// Sets *outTransient (when non-null) to true for retryable transport failures.
[[nodiscard]]
auto NativeHttpPerform(const NativeHttpRequest& req, bool* outTransient = nullptr)
    -> std::expected<NativeHttpResponse, Error>;

// Clears all pooled connections (clean shutdown / tests).
void NativeHttpResetPool();

} // namespace Agni::Project::RegistryInternal
