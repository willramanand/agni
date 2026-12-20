#include "package/error.h"
#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "package/registry/TarArchive.hpp"
#include "platform/environment.h"
#include "registry_source.hpp"
#include "toml_include.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace crux::project {
namespace fs = std::filesystem;

namespace registry_internal {

std::string shown(std::string_view text) {
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return c != '\n' && (b < 0x20 || b == 0x7f || b > 0x7f);
        },
        '?');
    return out;
}

bool is_lower_hex64(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

bool valid_bearer_token_syntax(std::string_view token) {
    if (token.empty() || token.size() > 512) {
        return false;
    }
    return std::all_of(token.begin(), token.end(), [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return b > 0x20 && b < 0x7f;
    });
}

std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return 10 + (c - 'a');
        }
        if (c >= 'A' && c <= 'F') {
            return 10 + (c - 'A');
        }
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string url_encode(std::string_view in) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 16);
    for (char ch : in) {
        const auto b = static_cast<unsigned char>(ch);
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
            b == '-' || b == '_' || b == '.' || b == '~') {
            out.push_back(static_cast<char>(b));
        } else {
            out.push_back('%');
            out.push_back(hex[(b >> 4U) & 0xFU]);
            out.push_back(hex[b & 0xFU]);
        }
    }
    return out;
}

} // namespace registry_internal

namespace {

constexpr std::string_view default_reg_url = "https://pkg.agnilang.org";
constexpr size_t max_registry_url_bytes = 2048;

using registry_internal::abs_agni_env_path;
using registry_internal::abs_env_path;
using registry_internal::allow_insecure_registry;
using registry_internal::atomic_write_text;
using registry_internal::check_credentials_permissions;
using registry_internal::hydrate_config_json;
using registry_internal::is_loopback_http;
using registry_internal::reg_error;
using registry_internal::shown;
using registry_internal::valid_bearer_token_syntax;

struct ConfiguredRegistryEntry {
    RegistryConfig cfg;
    bool has_api = false;
    bool has_index = false;
    bool has_dl = false;
};

std::expected<void, Error> read_config_table(
    const fs::path& cfg_path, std::string& default_reg,
    std::map<std::string, ConfiguredRegistryEntry>& named) {
    std::error_code ec;
    if (!fs::is_regular_file(cfg_path, ec)) {
        return {};
    }
    std::ifstream in(cfg_path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    auto tbl_res = crux::TryParseToml(ss.str(), cfg_path.string());
    if (!tbl_res) {
        return reg_error("PKG0001", "invalid TOML in " + cfg_path.string() + ": " +
                                        tbl_res.error().description);
    }
    const toml::table& tbl = *tbl_res;
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return {};
    }
    for (const auto& [key, node] : *regs) {
        const std::string k(key.str());
        if (k == "default") {
            if (const auto* s = node.as_string()) {
                default_reg = s->get();
            } else {
                return reg_error("PKG0001",
                                 "[registries].default must be a string in " + cfg_path.string());
            }
            continue;
        }
        ConfiguredRegistryEntry entry;
        entry.cfg.name = k;
        if (const auto* s = node.as_string()) {
            if (!valid_registry_url(s->get())) {
                return reg_error("PKG0001", "invalid URL for [registries." + k + "]");
            }
            entry.cfg.canonical_url = canonical_registry_url(s->get());
            entry.cfg.api_url = entry.cfg.canonical_url + "/api/v1";
            entry.cfg.index_url = entry.cfg.canonical_url + "/index";
            entry.cfg.dl_url = entry.cfg.canonical_url + "/archives";
        } else if (const auto* sub = node.as_table()) {
            const auto str_or = [&](const char* fld) -> std::expected<std::string, Error> {
                if (const auto* sv = (*sub)[fld].as_string()) {
                    if (!valid_registry_url(sv->get())) {
                        return reg_error("PKG0001", "invalid " + std::string(fld) +
                                                        " URL for [registries." + k + "]");
                    }
                    return canonical_registry_url(sv->get());
                }
                return std::string{};
            };
            auto api = str_or("api");
            if (!api) return std::unexpected(api.error());
            auto idx = str_or("index");
            if (!idx) return std::unexpected(idx.error());
            auto dl = str_or("dl");
            if (!dl) return std::unexpected(dl.error());
            auto url = str_or("url");
            if (!url) return std::unexpected(url.error());
            entry.cfg.api_url = std::move(*api);
            entry.cfg.index_url = std::move(*idx);
            entry.cfg.dl_url = std::move(*dl);
            entry.cfg.canonical_url = std::move(*url);
            entry.has_api = !entry.cfg.api_url.empty();
            entry.has_index = !entry.cfg.index_url.empty();
            entry.has_dl = !entry.cfg.dl_url.empty();
            if (entry.cfg.canonical_url.empty()) {
                if (!entry.cfg.api_url.empty()) {
                    entry.cfg.canonical_url =
                        entry.cfg.api_url.ends_with("/api/v1")
                            ? entry.cfg.api_url.substr(0, entry.cfg.api_url.size() - 7)
                            : entry.cfg.api_url;
                } else if (!entry.cfg.index_url.empty()) {
                    entry.cfg.canonical_url =
                        entry.cfg.index_url.ends_with("/index")
                            ? entry.cfg.index_url.substr(0, entry.cfg.index_url.size() - 6)
                            : entry.cfg.index_url;
                } else {
                    return reg_error("PKG0001",
                                     "[registries." + k + "] requires `url` or `api`/`index`");
                }
            }
            if (entry.cfg.api_url.empty()) {
                entry.cfg.api_url = entry.cfg.canonical_url + "/api/v1";
            }
            if (entry.cfg.index_url.empty()) {
                entry.cfg.index_url = entry.cfg.canonical_url + "/index";
            }
            if (entry.cfg.dl_url.empty()) {
                entry.cfg.dl_url = entry.cfg.canonical_url + "/archives";
            }
        } else {
            return reg_error("PKG0001", "[registries." + k + "] must be a string or table");
        }
        named[k] = std::move(entry);
    }
    return {};
}

} // namespace

std::string_view default_registry_url() {
    return default_reg_url;
}

std::expected<fs::path, Error> try_registry_config_dir() {
    if (const auto cfg = abs_agni_env_path("CONFIG_DIR")) {
        return *cfg;
    }
    if (const auto home = abs_agni_env_path("HOME")) {
        return *home;
    }
#ifdef _WIN32
    if (const auto appdata = abs_env_path("APPDATA")) {
        return *appdata / "agni";
    }
    if (const auto local = abs_env_path("LOCALAPPDATA")) {
        return *local / "agni";
    }
#else
    if (const auto xdg = abs_env_path("XDG_CONFIG_HOME")) {
        return *xdg / "agni";
    }
    if (const auto home = abs_env_path("HOME")) {
        return *home / ".config" / "agni";
    }
#endif
    return reg_error("PKG0002",
                     "cannot locate registry config directory; set AGNI_CONFIG_DIR or AGNI_HOME");
}

// Wave R6: remove once cli/lsp switch to Try*
fs::path registry_config_dir() {
    auto res = try_registry_config_dir();
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<fs::path, Error> try_registry_cache_root() {
    auto root = try_git_cache_root();
    if (!root) {
        return std::unexpected(root.error());
    }
    return root->parent_path() / "registry";
}

// Wave R6: remove once cli/lsp switch to Try*
fs::path registry_cache_root() {
    auto res = try_registry_cache_root();
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::string canonical_registry_url(std::string_view url) {
    std::string out(url);
    while (out.size() > 8 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool valid_registry_url(std::string_view url) {
    if (url.empty() || url.size() > max_registry_url_bytes) {
        return false;
    }
    for (char c : url) {
        const auto b = static_cast<unsigned char>(c);
        if (b <= 0x20 || b >= 0x7f || c == '\\' || c == '@' || c == '#' || c == '?' ||
            ((c == '[' || c == ']') && !url.starts_with("http://["))) {
            return false;
        }
    }
    if (url.starts_with("https://")) {
        const auto rest = url.substr(8);
        const auto slash = rest.find('/');
        const auto host = slash == std::string_view::npos ? rest : rest.substr(0, slash);
        return !host.empty() && host.front() != '.' && host.front() != ':';
    }
    if (url.starts_with("http://")) {
        return allow_insecure_registry() && is_loopback_http(url.substr(7));
    }
    return false;
}

bool valid_registry_package_name(std::string_view name) {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    if (name.front() < 'a' || name.front() > 'z') {
        return false;
    }
    if (name.back() == '-' || name.back() == '_') {
        return false;
    }
    if (name.find("--") != std::string_view::npos || name.find("__") != std::string_view::npos) {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    static const std::set<std::string_view> reserved = {"std",  "core", "c",   "main",
                                                        "test", "agni", "crux"};
    return !reserved.contains(name);
}

std::string canonical_package_name(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (c == '-') {
            c = '_';
        }
    }
    return out;
}

std::expected<std::string, Error> try_sparse_index_relpath(std::string_view pkg_name) {
    if (!valid_registry_package_name(pkg_name)) {
        return reg_error("PKG0001", "invalid registry package name: " + shown(pkg_name));
    }
    const std::string name(pkg_name);
    if (name.size() == 1) {
        return "index/1/" + name;
    }
    if (name.size() == 2) {
        return "index/2/" + name;
    }
    if (name.size() == 3) {
        return "index/3/" + name.substr(0, 1) + "/" + name;
    }
    return "index/" + name.substr(0, 2) + "/" + name.substr(2, 2) + "/" + name;
}

// Wave R6: remove once cli/lsp switch to Try*
std::string sparse_index_relpath(std::string_view pkg_name) {
    auto res = try_sparse_index_relpath(pkg_name);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<RegistryConfig, Error> try_resolve_registry_config(const fs::path& project_root,
                                                                 const std::string& name_or_url,
                                                                 bool offline,
                                                                 bool allow_remote_config) {
    std::string chosen_default(default_reg_url);
    std::map<std::string, ConfiguredRegistryEntry> named;

    const auto cfg_dir = try_registry_config_dir();
    if (!cfg_dir) {
        return std::unexpected(cfg_dir.error());
    }
    if (auto ok = read_config_table(*cfg_dir / "config.toml", chosen_default, named); !ok) {
        return std::unexpected(ok.error());
    }
    if (!project_root.empty()) {
        std::error_code ec;
        const fs::path agni_cfg = project_root / ".agni" / "config.toml";
        if (fs::is_regular_file(agni_cfg, ec)) {
            if (auto ok = read_config_table(agni_cfg, chosen_default, named); !ok) {
                return std::unexpected(ok.error());
            }
        }
    }

    std::string key = name_or_url;
    if (key.empty()) {
        const auto env_url = TryAgniEnv("REGISTRY_URL");
        if (!env_url) {
            return reg_error("PKG0002", env_url.error());
        }
        if (*env_url && !(*env_url)->empty()) {
            key = **env_url;
        } else {
            key = chosen_default;
        }
    }

    if (const auto it = named.find(key); it != named.end()) {
        RegistryConfig cfg = it->second.cfg;
        if (auto ok = hydrate_config_json(cfg, offline, allow_remote_config, !it->second.has_api,
                                          !it->second.has_index, !it->second.has_dl);
            !ok) {
            return std::unexpected(ok.error());
        }
        return cfg;
    }

    if (!valid_registry_url(key)) {
        return reg_error("PKG0001", "invalid or unconfigured registry: " + shown(key));
    }
    const std::string canon_key = canonical_registry_url(key);
    for (const auto& [alias, entry] : named) {
        (void)alias;
        if (entry.cfg.canonical_url == canon_key) {
            RegistryConfig cfg = entry.cfg;
            if (auto ok = hydrate_config_json(cfg, offline, allow_remote_config, !entry.has_api,
                                              !entry.has_index, !entry.has_dl);
                !ok) {
                return std::unexpected(ok.error());
            }
            return cfg;
        }
    }

    RegistryConfig cfg;
    cfg.canonical_url = canon_key;
    cfg.api_url = cfg.canonical_url + "/api/v1";
    cfg.index_url = cfg.canonical_url + "/index";
    cfg.dl_url = cfg.canonical_url + "/archives";
    if (auto ok = hydrate_config_json(cfg, offline, allow_remote_config); !ok) {
        return std::unexpected(ok.error());
    }
    return cfg;
}

// Wave R6: remove once cli/lsp switch to Try*
RegistryConfig resolve_registry_config(const fs::path& project_root, const std::string& name_or_url,
                                       bool offline, bool allow_remote_config) {
    auto res = try_resolve_registry_config(project_root, name_or_url, offline, allow_remote_config);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<std::optional<std::string>, Error> try_load_registry_token(
    const RegistryConfig& cfg) {
    const auto env_tok = TryAgniEnv("REGISTRY_TOKEN");
    if (!env_tok) {
        return reg_error("PKG0003", env_tok.error());
    }
    if (*env_tok && !(*env_tok)->empty()) {
        if (!valid_bearer_token_syntax(**env_tok)) {
            return reg_error("PKG0003", "AGNI_REGISTRY_TOKEN contains invalid token characters");
        }
        return std::optional<std::string>(**env_tok);
    }
    const auto cfg_dir = try_registry_config_dir();
    if (!cfg_dir) {
        return std::unexpected(cfg_dir.error());
    }
    const fs::path cred_path = *cfg_dir / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return std::optional<std::string>{std::nullopt};
    }
    if (auto ok = check_credentials_permissions(cred_path); !ok) {
        return std::unexpected(ok.error());
    }
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        return reg_error("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    auto tbl_res = crux::TryParseToml(ss.str(), cred_path.string());
    if (!tbl_res) {
        return reg_error("PKG0003", "invalid TOML in " + cred_path.string() + ": " +
                                        tbl_res.error().description);
    }
    const toml::table& tbl = *tbl_res;
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return std::optional<std::string>{std::nullopt};
    }
    const auto* entry = (*regs)[cfg.canonical_url].as_table();
    if (!entry) {
        return std::optional<std::string>{std::nullopt};
    }
    if (const auto* tok = (*entry)["token"].as_string()) {
        if (!valid_bearer_token_syntax(tok->get())) {
            return reg_error("PKG0003", "stored token in credentials.toml is malformed");
        }
        return std::optional<std::string>(tok->get());
    }
    return std::optional<std::string>{std::nullopt};
}

// Wave R6: remove once cli/lsp switch to Try*
std::optional<std::string> load_registry_token(const RegistryConfig& cfg) {
    auto res = try_load_registry_token(cfg);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

std::expected<void, Error> try_save_registry_token(const RegistryConfig& cfg,
                                                   const std::string& token) {
    if (!valid_bearer_token_syntax(token)) {
        return reg_error("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const auto cfg_dir = try_registry_config_dir();
    if (!cfg_dir) {
        return std::unexpected(cfg_dir.error());
    }
    const fs::path cred_path = *cfg_dir / "credentials.toml";
    std::error_code ec;
    toml::table root_tbl;
    if (fs::is_regular_file(cred_path, ec)) {
        if (auto ok = check_credentials_permissions(cred_path); !ok) {
            return std::unexpected(ok.error());
        }
        std::ifstream in(cred_path, std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            if (auto parsed = crux::TryParseToml(ss.str(), cred_path.string())) {
                root_tbl = std::move(*parsed);
            } else {
                root_tbl = toml::table{};
            }
        }
    }
    if (!root_tbl["registries"].is_table()) {
        root_tbl.insert_or_assign("registries", toml::table{});
    }
    auto* regs = root_tbl["registries"].as_table();
    regs->insert_or_assign(cfg.canonical_url, toml::table{{"token", token}});
    std::ostringstream out;
    out << root_tbl << '\n';
    return atomic_write_text(cred_path, out.str(), true);
}

// Wave R6: remove once cli/lsp switch to Try*
void save_registry_token(const RegistryConfig& cfg, const std::string& token) {
    auto res = try_save_registry_token(cfg, token);
    if (!res) {
        throw res.error();
    }
}

std::expected<bool, Error> try_remove_registry_token(const RegistryConfig& cfg) {
    const auto cfg_dir = try_registry_config_dir();
    if (!cfg_dir) {
        return std::unexpected(cfg_dir.error());
    }
    const fs::path cred_path = *cfg_dir / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return false;
    }
    if (auto ok = check_credentials_permissions(cred_path); !ok) {
        return std::unexpected(ok.error());
    }
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        return reg_error("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    auto root_tbl_res = crux::TryParseToml(ss.str(), cred_path.string());
    if (!root_tbl_res) {
        return reg_error("PKG0003", "invalid TOML in " + cred_path.string() + ": " +
                                        root_tbl_res.error().description);
    }
    toml::table root_tbl = std::move(*root_tbl_res);
    auto* regs = root_tbl["registries"].as_table();
    if (!regs || !regs->contains(cfg.canonical_url)) {
        return false;
    }
    regs->erase(cfg.canonical_url);
    std::ostringstream out;
    out << root_tbl << '\n';
    if (auto ok = atomic_write_text(cred_path, out.str(), true); !ok) {
        return std::unexpected(ok.error());
    }
    return true;
}

// Wave R6: remove once cli/lsp switch to Try*
bool remove_registry_token(const RegistryConfig& cfg) {
    auto res = try_remove_registry_token(cfg);
    if (!res) {
        throw res.error();
    }
    return *res;
}

std::expected<void, Error> try_unpack_verified_tar_gz(const std::vector<uint8_t>& bytes,
                                                      const fs::path& staging_dir) {
    return registry_internal::unpack_tar_gz_verified(bytes, staging_dir);
}

// Wave R6: remove once cli/lsp switch to Try*
void unpack_verified_tar_gz(const std::vector<uint8_t>& bytes, const fs::path& staging_dir) {
    auto res = try_unpack_verified_tar_gz(bytes, staging_dir);
    if (!res) {
        throw res.error();
    }
}

std::expected<PackedArchive, Error> try_pack_package_tar_gz(const fs::path& package_root) {
    return registry_internal::pack_tar_gz_deterministic(package_root);
}

// Wave R6: remove once cli/lsp switch to Try*
PackedArchive pack_package_tar_gz(const fs::path& package_root) {
    auto res = try_pack_package_tar_gz(package_root);
    if (!res) {
        throw res.error();
    }
    return std::move(*res);
}

} // namespace crux::project
