#pragma once

#include "git_source.hpp"
#include "package/error.h"
#include <expected>
#include <filesystem>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::project {

struct RegistryConfig {
    std::string name;          // alias from config ("default", "corp") or empty
    std::string canonical_url; // e.g. "https://pkg.agnilang.org" (no trailing '/')
    std::string api_url;       // e.g. "https://pkg.agnilang.org/api/v1"
    std::string index_url;     // e.g. "https://static.pkg.agnilang.org/index"
    std::string dl_url;        // e.g. "https://static.pkg.agnilang.org/archives"
};

struct RegistryIndexDep {
    std::string name;
    std::string package;
    std::string req;
    std::string registry;
    std::vector<std::string> features;
    bool default_features = true;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct RegistryIndexVersion {
    std::string name;
    std::string vers;
    std::string cksum;       // 64-hex SHA-256 of .tar.gz
    std::string tree_blake3; // 64-hex BLAKE3 tree_checksum
    bool yanked = false;
    std::vector<RegistryIndexDep> deps;
    std::map<std::string, std::vector<std::string>> features;
};

struct RegistryOrigin {
    std::string registry;
    std::string package;
    std::string version;
    std::string archive_sha256;
    std::string checksum;
};

struct PackedArchive {
    std::vector<uint8_t> bytes;
    size_t uncompressed_bytes = 0;
    std::string archive_sha256;
    std::string tree_blake3;
    std::vector<std::string> files;
};

struct PublishSummary {
    std::string name;
    std::string version;
    std::string registry;
    std::string archive_sha256;
    std::string tree_blake3;
    size_t uncompressed_bytes = 0;
    size_t compressed_bytes = 0;
    std::vector<std::string> files;
    bool dry_run = false;
};

inline constexpr size_t max_registry_archive_bytes = size_t{10} * 1024 * 1024;
inline constexpr size_t max_registry_unpacked_bytes = size_t{64} * 1024 * 1024;
inline constexpr size_t max_registry_single_file_bytes = size_t{16} * 1024 * 1024;
inline constexpr size_t max_registry_entries = 4096;
inline constexpr size_t max_registry_manifest_bytes = size_t{256} * 1024;

// Default public registry URL used when [registries] and AGNI_REGISTRY_URL are unset.
std::string_view default_registry_url();

// Directory holding credentials.toml and user config.toml.
[[nodiscard]] std::expected<std::filesystem::path, Error> try_registry_config_dir();
std::filesystem::path registry_config_dir();
// Directory holding cached registry indexes and extracted checkouts.
[[nodiscard]] std::expected<std::filesystem::path, Error> try_registry_cache_root();
std::filesystem::path registry_cache_root();

// Strips trailing slashes and validates scheme/host safety.
// Permits `https://...`, or `http://127.0.0.1:<port>`, `http://localhost:<port>`,
// `http://[::1]:<port>` ONLY when AGNI_ALLOW_INSECURE_REGISTRY=1.
bool valid_registry_url(std::string_view url);
std::string canonical_registry_url(std::string_view url);

// Server & spec §4.2 rules: 1..=64 ASCII [a-z][a-z0-9_-]*, no trailing -/_ or --/__, not reserved.
bool valid_registry_package_name(std::string_view name);
std::string canonical_package_name(std::string_view name);
[[nodiscard]] std::expected<std::string, Error> try_sparse_index_relpath(std::string_view pkg_name);
std::string sparse_index_relpath(std::string_view pkg_name);

// Resolves registry alias or URL using CLI/dep override -> AGNI_REGISTRY_URL ->
// <project>/.agni/config.toml -> <config_dir>/config.toml -> default URL, then hydrates
// config.json (online or from cache if offline) unless endpoints were explicitly specified.
[[nodiscard]] std::expected<RegistryConfig, Error> try_resolve_registry_config(
    const std::filesystem::path& project_root, const std::string& name_or_url = {},
    bool offline = false, bool allow_remote_config = true);
RegistryConfig resolve_registry_config(const std::filesystem::path& project_root,
                                       const std::string& name_or_url = {}, bool offline = false,
                                       bool allow_remote_config = true);

// Credential helpers (<config_dir>/credentials.toml, overridden on read by AGNI_REGISTRY_TOKEN).
[[nodiscard]] std::expected<std::optional<std::string>, Error> try_load_registry_token(
    const RegistryConfig& cfg);
std::optional<std::string> load_registry_token(const RegistryConfig& cfg);
[[nodiscard]] std::expected<void, Error> try_save_registry_token(const RegistryConfig& cfg,
                                                                 const std::string& token);
void save_registry_token(const RegistryConfig& cfg, const std::string& token);
[[nodiscard]] std::expected<bool, Error> try_remove_registry_token(const RegistryConfig& cfg);
bool remove_registry_token(const RegistryConfig& cfg);

// Sparse index fetch (ETag / 304 conditional cache) and cache-only read.
[[nodiscard]] std::expected<std::vector<RegistryIndexVersion>, Error> try_fetch_sparse_index(
    const RegistryConfig& cfg, const std::string& pkg_name, bool offline);
std::vector<RegistryIndexVersion> fetch_sparse_index(const RegistryConfig& cfg,
                                                     const std::string& pkg_name, bool offline);
[[nodiscard]] std::expected<std::vector<RegistryIndexVersion>, Error> try_read_cached_sparse_index(
    const RegistryConfig& cfg, const std::string& pkg_name);
std::vector<RegistryIndexVersion> read_cached_sparse_index(const RegistryConfig& cfg,
                                                           const std::string& pkg_name);

// Zero-trust archive download + SHA-256 + strict POSIX ustar/PAX extraction + tree_checksum check.
[[nodiscard]] std::expected<std::filesystem::path, Error> try_registry_checkout(
    const RegistryConfig& cfg, const std::string& pkg_name, const std::string& version,
    const std::string& expected_archive_sha256, const std::string& expected_tree_blake3,
    GitFetch fetch);
std::filesystem::path registry_checkout(const RegistryConfig& cfg, const std::string& pkg_name,
                           const std::string& version, const std::string& expected_archive_sha256,
                           const std::string& expected_tree_blake3, GitFetch fetch);
const RegistryOrigin* registry_origin(const std::filesystem::path& root);

// Deterministic .tar.gz builder & strict bounded extractor.
[[nodiscard]] std::expected<PackedArchive, Error> try_pack_package_tar_gz(
    const std::filesystem::path& package_root);
PackedArchive pack_package_tar_gz(const std::filesystem::path& package_root);
[[nodiscard]] std::expected<void, Error> try_unpack_verified_tar_gz(
    const std::vector<uint8_t>& bytes, const std::filesystem::path& staging_dir);
void unpack_verified_tar_gz(const std::vector<uint8_t>& bytes, const std::filesystem::path& staging_dir);

// CLI auth / publish / yank / owner operations.
[[nodiscard]] std::expected<std::string, Error> try_registry_whoami(const RegistryConfig& cfg,
                                                                    const std::string& token);
std::string registry_whoami(const RegistryConfig& cfg, const std::string& token);
[[nodiscard]] std::expected<std::string, Error> try_registry_login_browser(
    const RegistryConfig& cfg);
std::string registry_login_browser(const RegistryConfig& cfg);
[[nodiscard]] std::expected<std::string, Error> try_registry_login_device(
    const RegistryConfig& cfg);
std::string registry_login_device(const RegistryConfig& cfg);
[[nodiscard]] std::expected<PublishSummary, Error> try_registry_publish(
    const std::filesystem::path& project_root, const std::string& registry_opt, bool dry_run,
    bool allow_dirty);
PublishSummary registry_publish(const std::filesystem::path& project_root, const std::string& registry_opt,
                                bool dry_run, bool allow_dirty);
[[nodiscard]] std::expected<void, Error> try_registry_yank(const RegistryConfig& cfg,
                                                           const std::string& pkg_name,
                                                           const std::string& version, bool undo,
                                                           const std::string& reason);
void registry_yank(const RegistryConfig& cfg, const std::string& pkg_name,
                   const std::string& version, bool undo, const std::string& reason);
[[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>, Error>
try_registry_owners(const RegistryConfig& cfg, const std::string& pkg_name);
std::vector<std::pair<std::string, std::string>> registry_owners(const RegistryConfig& cfg,
                                                                 const std::string& pkg_name);
[[nodiscard]] std::expected<void, Error> try_registry_owner_mutate(const RegistryConfig& cfg,
                                                                   const std::string& pkg_name,
                                                                   const std::string& github_login,
                                                                   bool add);
void registry_owner_mutate(const RegistryConfig& cfg, const std::string& pkg_name,
                           const std::string& github_login, bool add);

// Helpers exposed for testing or unit verification of archive/index helpers cleanly.
} // namespace crux::project
