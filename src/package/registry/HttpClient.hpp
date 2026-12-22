#pragma once

#include "package/Error.hpp"
#include "RegistrySource.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Project::RegistryInternal
{

auto AbsEnvPath(const char* name) -> std::optional<std::filesystem::path>;
auto AbsAgniEnvPath(const char* suffix) -> std::optional<std::filesystem::path>;
auto TrimCopy(std::string_view sv) -> std::string;
auto RegistryDirId(std::string_view canonicalUrl) -> std::string;
auto JsonTextView(const std::vector<uint8_t>& bytes) -> std::string;

auto AllowInsecureRegistry() -> bool;
auto IsLoopbackHttp(std::string_view rest) -> bool;

struct TempDirGuard
{
    std::filesystem::path m_Dir;
    TempDirGuard() = default;
    ~TempDirGuard();
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    [[nodiscard]]
    static auto Create(const std::filesystem::path& parent, std::string_view tag) -> std::expected<TempDirGuard, Error>;
    TempDirGuard(TempDirGuard&& other) noexcept : m_Dir(std::move(other.m_Dir))
    {
        other.m_Dir.clear();
    }
    auto operator=(TempDirGuard&& other) noexcept -> TempDirGuard&;
};

[[nodiscard]]
auto AtomicWriteText(const std::filesystem::path& target, std::string_view content, bool ownerOnly = false)
    -> std::expected<void, Error>;
[[nodiscard]]
auto CheckCredentialsPermissions(const std::filesystem::path& credPath) -> std::expected<void, Error>;

[[nodiscard]]
auto FindCurlProgram() -> std::expected<std::string, Error>;
[[nodiscard]]
auto EscapeCurlCfg(std::string_view value) -> std::expected<std::string, Error>;

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct HttpResponse
{
    int m_Status = 0;
    std::vector<uint8_t> m_Body;
    std::map<std::string, std::string> m_Headers;
};

[[nodiscard]]
auto ParseCacheControlMaxAge(const std::map<std::string, std::string>& headers) -> std::optional<int64_t>;
[[nodiscard]]
auto ParseRetryAfterSeconds(const std::map<std::string, std::string>& headers) -> std::optional<int64_t>;
void ClearConfigJsonMemoryCache();

[[nodiscard]]
auto HttpRequest(const std::string& method, const std::string& url,
                 const std::vector<std::pair<std::string, std::string>>& headers = {},
                 const std::vector<uint8_t>* reqBody = nullptr, size_t maxDownload = k_MaxRegistryArchiveBytes)
    -> std::expected<HttpResponse, Error>;
auto BodyErrorHint(const HttpResponse& resp) -> std::string;

[[nodiscard]]
auto HydrateConfigJson(RegistryConfig& cfg, bool offline, bool allowRemote, bool fillApi = true, bool fillIndex = true,
                       bool fillDl = true) -> std::expected<void, Error>;

} // namespace Agni::Project::RegistryInternal
