#include "package/error.h"
#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "package/registry/TarArchive.hpp"
#include "platform/environment.h"
#include "registry_source.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

#include <toml.hpp>

namespace crux::project {
namespace fs = std::filesystem;

namespace registry_internal {

[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}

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
using registry_internal::fail;
using registry_internal::hydrate_config_json;
using registry_internal::is_loopback_http;
using registry_internal::shown;
using registry_internal::valid_bearer_token_syntax;

struct ConfiguredRegistryEntry {
    RegistryConfig cfg;
    bool has_api = false;
    bool has_index = false;
    bool has_dl = false;
};

void read_config_table(const fs::path& cfg_path, std::string& default_reg,
                       std::map<std::string, ConfiguredRegistryEntry>& named) {
    std::error_code ec;
    if (!fs::is_regular_file(cfg_path, ec)) {
        return;
    }
    std::ifstream in(cfg_path, std::ios::binary);
    if (!in) {
        return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    toml::table tbl;
    try {
        tbl = toml::parse(ss.str(), cfg_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0001",
             "invalid TOML in " + cfg_path.string() + ": " + std::string(err.description()));
    }
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return;
    }
    for (const auto& [key, node] : *regs) {
        const std::string k(key.str());
        if (k == "default") {
            if (const auto* s = node.as_string()) {
                default_reg = s->get();
            } else {
                fail("PKG0001", "[registries].default must be a string in " + cfg_path.string());
            }
            continue;
        }
        ConfiguredRegistryEntry entry;
        entry.cfg.name = k;
        if (const auto* s = node.as_string()) {
            if (!valid_registry_url(s->get())) {
                fail("PKG0001", "invalid URL for [registries." + k + "]");
            }
            entry.cfg.canonical_url = canonical_registry_url(s->get());
            entry.cfg.api_url = entry.cfg.canonical_url + "/api/v1";
            entry.cfg.index_url = entry.cfg.canonical_url + "/index";
            entry.cfg.dl_url = entry.cfg.canonical_url + "/archives";
        } else if (const auto* sub = node.as_table()) {
            const auto str_or = [&](const char* fld) -> std::string {
                if (const auto* sv = (*sub)[fld].as_string()) {
                    if (!valid_registry_url(sv->get())) {
                        fail("PKG0001",
                             "invalid " + std::string(fld) + " URL for [registries." + k + "]");
                    }
                    return canonical_registry_url(sv->get());
                }
                return {};
            };
            entry.cfg.api_url = str_or("api");
            entry.cfg.index_url = str_or("index");
            entry.cfg.dl_url = str_or("dl");
            entry.cfg.canonical_url = str_or("url");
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
                    fail("PKG0001", "[registries." + k + "] requires `url` or `api`/`index`");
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
            fail("PKG0001", "[registries." + k + "] must be a string or table");
        }
        named[k] = std::move(entry);
    }
}

} // namespace

std::string_view default_registry_url() {
    return default_reg_url;
}

fs::path registry_config_dir() {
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
    fail("PKG0002", "cannot locate registry config directory; set AGNI_CONFIG_DIR or AGNI_HOME");
}

fs::path registry_cache_root() {
    return git_cache_root().parent_path() / "registry";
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

std::string sparse_index_relpath(std::string_view pkg_name) {
    if (!valid_registry_package_name(pkg_name)) {
        fail("PKG0001", "invalid registry package name: " + shown(pkg_name));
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

RegistryConfig resolve_registry_config(const fs::path& project_root, const std::string& name_or_url,
                                       bool offline, bool allow_remote_config) {
    std::string chosen_default(default_reg_url);
    std::map<std::string, ConfiguredRegistryEntry> named;

    read_config_table(registry_config_dir() / "config.toml", chosen_default, named);
    if (!project_root.empty()) {
        std::error_code ec;
        const fs::path agni_cfg = project_root / ".agni" / "config.toml";
        if (fs::is_regular_file(agni_cfg, ec)) {
            read_config_table(agni_cfg, chosen_default, named);
        }
    }

    std::string key = name_or_url;
    if (key.empty()) {
        if (const auto env_url = AgniEnv("REGISTRY_URL"); env_url && !env_url->empty()) {
            key = *env_url;
        } else {
            key = chosen_default;
        }
    }

    if (const auto it = named.find(key); it != named.end()) {
        RegistryConfig cfg = it->second.cfg;
        hydrate_config_json(cfg, offline, allow_remote_config, !it->second.has_api,
                            !it->second.has_index, !it->second.has_dl);
        return cfg;
    }

    if (!valid_registry_url(key)) {
        fail("PKG0001", "invalid or unconfigured registry: " + shown(key));
    }
    const std::string canon_key = canonical_registry_url(key);
    for (const auto& [alias, entry] : named) {
        (void)alias;
        if (entry.cfg.canonical_url == canon_key) {
            RegistryConfig cfg = entry.cfg;
            hydrate_config_json(cfg, offline, allow_remote_config, !entry.has_api, !entry.has_index,
                                !entry.has_dl);
            return cfg;
        }
    }

    RegistryConfig cfg;
    cfg.canonical_url = canon_key;
    cfg.api_url = cfg.canonical_url + "/api/v1";
    cfg.index_url = cfg.canonical_url + "/index";
    cfg.dl_url = cfg.canonical_url + "/archives";
    hydrate_config_json(cfg, offline, allow_remote_config);
    return cfg;
}

std::optional<std::string> load_registry_token(const RegistryConfig& cfg) {
    if (const auto env_tok = AgniEnv("REGISTRY_TOKEN"); env_tok && !env_tok->empty()) {
        if (!valid_bearer_token_syntax(*env_tok)) {
            fail("PKG0003", "AGNI_REGISTRY_TOKEN contains invalid token characters");
        }
        return *env_tok;
    }
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return std::nullopt;
    }
    check_credentials_permissions(cred_path);
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        fail("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    toml::table tbl;
    try {
        tbl = toml::parse(ss.str(), cred_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0003",
             "invalid TOML in " + cred_path.string() + ": " + std::string(err.description()));
    }
    const auto* regs = tbl["registries"].as_table();
    if (!regs) {
        return std::nullopt;
    }
    const auto* entry = (*regs)[cfg.canonical_url].as_table();
    if (!entry) {
        return std::nullopt;
    }
    if (const auto* tok = (*entry)["token"].as_string()) {
        if (!valid_bearer_token_syntax(tok->get())) {
            fail("PKG0003", "stored token in credentials.toml is malformed");
        }
        return tok->get();
    }
    return std::nullopt;
}

void save_registry_token(const RegistryConfig& cfg, const std::string& token) {
    if (!valid_bearer_token_syntax(token)) {
        fail("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    toml::table root_tbl;
    if (fs::is_regular_file(cred_path, ec)) {
        check_credentials_permissions(cred_path);
        std::ifstream in(cred_path, std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            try {
                root_tbl = toml::parse(ss.str(), cred_path.string());
            } catch (...) {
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
    atomic_write_text(cred_path, out.str(), true);
}

bool remove_registry_token(const RegistryConfig& cfg) {
    const fs::path cred_path = registry_config_dir() / "credentials.toml";
    std::error_code ec;
    if (!fs::is_regular_file(cred_path, ec)) {
        return false;
    }
    check_credentials_permissions(cred_path);
    std::ifstream in(cred_path, std::ios::binary);
    if (!in) {
        fail("PKG0003", "cannot read credentials file " + cred_path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    toml::table root_tbl;
    try {
        root_tbl = toml::parse(ss.str(), cred_path.string());
    } catch (const toml::parse_error& err) {
        fail("PKG0003",
             "invalid TOML in " + cred_path.string() + ": " + std::string(err.description()));
    }
    auto* regs = root_tbl["registries"].as_table();
    if (!regs || !regs->contains(cfg.canonical_url)) {
        return false;
    }
    regs->erase(cfg.canonical_url);
    std::ostringstream out;
    out << root_tbl << '\n';
    atomic_write_text(cred_path, out.str(), true);
    return true;
}

void unpack_verified_tar_gz(const std::vector<uint8_t>& bytes, const fs::path& staging_dir) {
    registry_internal::unpack_tar_gz_verified(bytes, staging_dir);
}

PackedArchive pack_package_tar_gz(const fs::path& package_root) {
    return registry_internal::pack_tar_gz_deterministic(package_root);
}

} // namespace crux::project
