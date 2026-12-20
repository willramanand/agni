#ifndef AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_

#include "registry_source.hpp"

#include <cstddef>
#include <cstdint>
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
    explicit TempDirGuard(const std::filesystem::path& parent, std::string_view tag);
    ~TempDirGuard();
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

void atomic_write_text(const std::filesystem::path& target, std::string_view content,
                       bool owner_only = false);
void check_credentials_permissions(const std::filesystem::path& cred_path);

std::string find_curl_program();
std::string escape_curl_cfg(std::string_view value);

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct HttpResponse {
    int status = 0;
    std::vector<uint8_t> body;
    std::map<std::string, std::string> headers;
};

HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::vector<std::pair<std::string, std::string>>& headers = {},
                          const std::vector<uint8_t>* req_body = nullptr,
                          size_t max_download = max_registry_archive_bytes);
std::string body_error_hint(const HttpResponse& resp);

void hydrate_config_json(RegistryConfig& cfg, bool offline, bool allow_remote, bool fill_api = true,
                         bool fill_index = true, bool fill_dl = true);

} // namespace crux::project::registry_internal

#endif // AGNI_SRC_PACKAGE_REGISTRY_HTTP_CLIENT_HPP_
