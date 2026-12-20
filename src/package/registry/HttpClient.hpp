#ifndef AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_

#include "package/error.h"
#include "registry_source.hpp"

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

namespace crux::project::registry_internal {

std::optional<std::filesystem::path> abs_env_path(const char* name);
std::optional<std::filesystem::path> abs_agni_env_path(const char* suffix);
std::string trim_copy(std::string_view sv);
std::string registry_dir_id(std::string_view canonical_url);
std::string json_text_view(const std::vector<uint8_t>& bytes);

bool allow_insecure_registry();
bool is_loopback_http(std::string_view rest);

struct TempDirGuard {
    std::filesystem::path dir;
    TempDirGuard() = default;
    ~TempDirGuard();
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    [[nodiscard]] static std::expected<TempDirGuard, Error> create(
        const std::filesystem::path& parent, std::string_view tag);
    TempDirGuard(TempDirGuard&& other) noexcept : dir(std::move(other.dir)) {
        other.dir.clear();
    }
    TempDirGuard& operator=(TempDirGuard&& other) noexcept {
        if (this != &other) {
            dir = std::move(other.dir);
            other.dir.clear();
        }
        return *this;
    }
};

[[nodiscard]] std::expected<void, Error> atomic_write_text(const std::filesystem::path& target,
                                                           std::string_view content,
                                                           bool owner_only = false);
[[nodiscard]] std::expected<void, Error> check_credentials_permissions(
    const std::filesystem::path& cred_path);

[[nodiscard]] std::expected<std::string, Error> find_curl_program();
[[nodiscard]] std::expected<std::string, Error> escape_curl_cfg(std::string_view value);

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct HttpResponse {
    int status = 0;
    std::vector<uint8_t> body;
    std::map<std::string, std::string> headers;
};

[[nodiscard]] std::expected<HttpResponse, Error> http_request(
    const std::string& method, const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers = {},
    const std::vector<uint8_t>* req_body = nullptr,
    size_t max_download = max_registry_archive_bytes);
std::string body_error_hint(const HttpResponse& resp);

[[nodiscard]] std::expected<void, Error> hydrate_config_json(RegistryConfig& cfg, bool offline,
                                                             bool allow_remote,
                                                             bool fill_api = true,
                                                             bool fill_index = true,
                                                             bool fill_dl = true);

} // namespace crux::project::registry_internal

#endif // AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_
