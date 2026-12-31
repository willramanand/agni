#pragma once

#include "GitSource.hpp"
#include "package/Error.hpp"
#include <expected>
#include <filesystem>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Project
{

struct RegistryConfig
{
    std::string m_Name;         // alias from config ("default", "corp") or empty
    std::string m_CanonicalUrl; // e.g. "https://pkg.agnilang.org" (no trailing '/')
    std::string m_ApiUrl;       // e.g. "https://pkg.agnilang.org/api/v1"
    std::string m_IndexUrl;     // e.g. "https://static.pkg.agnilang.org/index"
    std::string m_DlUrl;        // e.g. "https://static.pkg.agnilang.org/archives"
    bool m_FillApi = true;
    bool m_FillIndex = true;
    bool m_FillDl = true;
    bool m_ConfigHydrated = false;
};

struct RegistryIndexDep
{
    std::string m_Name;
    std::string m_Package;
    std::string m_Req;
    std::string m_Registry;
    std::vector<std::string> m_Features;
    bool m_DefaultFeatures = true;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct RegistryIndexVersion
{
    std::string m_Name;
    std::string m_Vers;
    std::string m_Cksum;      // 64-hex SHA-256 of .tar.gz
    std::string m_TreeBlake3; // 64-hex BLAKE3 tree_checksum
    bool m_Yanked = false;
    std::vector<RegistryIndexDep> m_Deps;
    std::map<std::string, std::vector<std::string>> m_Features;
};

struct RegistryOrigin
{
    std::string m_Registry;
    std::string m_Package;
    std::string m_Version;
    std::string m_ArchiveSha256;
    std::string m_Checksum;
};

struct PackedArchive
{
    std::vector<uint8_t> m_Bytes;
    size_t m_UncompressedBytes = 0;
    std::string m_ArchiveSha256;
    std::string m_TreeBlake3;
    std::vector<std::string> m_Files;
};

struct PublishSummary
{
    std::string m_Name;
    std::string m_Version;
    std::string m_Registry;
    std::string m_ArchiveSha256;
    std::string m_TreeBlake3;
    size_t m_UncompressedBytes = 0;
    size_t m_CompressedBytes = 0;
    std::vector<std::string> m_Files;
    bool m_DryRun = false;
};

inline constexpr size_t k_MaxRegistryArchiveBytes = size_t{10} * 1024 * 1024;
inline constexpr size_t k_MaxRegistryUnpackedBytes = size_t{64} * 1024 * 1024;
inline constexpr size_t k_MaxRegistrySingleFileBytes = size_t{16} * 1024 * 1024;
inline constexpr size_t k_MaxRegistryEntries = 4096;
inline constexpr size_t k_MaxRegistryManifestBytes = size_t{256} * 1024;

// Default public registry URL used when [registries] and AGNI_REGISTRY_URL are unset.
auto DefaultRegistryUrl() -> std::string_view;

// Directory holding credentials.toml and user config.toml.
[[nodiscard]]
auto TryRegistryConfigDir() -> std::expected<std::filesystem::path, Error>;
// Directory holding cached registry indexes and extracted checkouts.
[[nodiscard]]
auto TryRegistryCacheRoot() -> std::expected<std::filesystem::path, Error>;

// Strips trailing slashes and validates scheme/host safety.
// Permits `https://...`, or `http://127.0.0.1:<port>`, `http://localhost:<port>`,
// `http://[::1]:<port>` ONLY when AGNI_ALLOW_INSECURE_REGISTRY=1.
auto ValidRegistryUrl(std::string_view url) -> bool;
auto CanonicalRegistryUrl(std::string_view url) -> std::string;

// Server & spec §4.2 rules: 1..=64 ASCII [a-z][a-z0-9_-]*, no trailing -/_ or --/__, not reserved.
auto ValidRegistryPackageName(std::string_view name) -> bool;
auto CanonicalPackageName(std::string_view name) -> std::string;
[[nodiscard]]
auto TrySparseIndexRelpath(std::string_view pkgName) -> std::expected<std::string, Error>;

// Resolves registry alias or URL using CLI/dep override -> AGNI_REGISTRY_URL ->
// <project>/.agni/config.toml -> <config_dir>/config.toml -> default URL, then hydrates
// config.json (online or from cache if offline) unless endpoints were explicitly specified.
[[nodiscard]]
auto TryResolveRegistryConfig(const std::filesystem::path& projectRoot, const std::string& nameOrUrl = {},
                              bool offline = false, bool allowRemoteConfig = true)
    -> std::expected<RegistryConfig, Error>;

// Credential helpers (<config_dir>/credentials.toml, overridden on read by AGNI_REGISTRY_TOKEN).
[[nodiscard]]
auto TryLoadRegistryToken(const RegistryConfig& cfg) -> std::expected<std::optional<std::string>, Error>;
[[nodiscard]]
auto TrySaveRegistryToken(const RegistryConfig& cfg, const std::string& token) -> std::expected<void, Error>;
[[nodiscard]]
auto TryRemoveRegistryToken(const RegistryConfig& cfg) -> std::expected<bool, Error>;

// Sparse index fetch (ETag / 304 conditional cache) and cache-only read.
[[nodiscard]]
auto TryFetchSparseIndex(const RegistryConfig& cfg, const std::string& pkgName, bool offline)
    -> std::expected<std::vector<RegistryIndexVersion>, Error>;
[[nodiscard]]
auto TryReadCachedSparseIndex(const RegistryConfig& cfg, const std::string& pkgName)
    -> std::expected<std::vector<RegistryIndexVersion>, Error>;

// Zero-trust archive download + SHA-256 + strict POSIX ustar/PAX extraction + tree_checksum check.
[[nodiscard]]
auto TryRegistryCheckout(const RegistryConfig& cfg, const std::string& pkgName, const std::string& version,
                         const std::string& expectedArchiveSha256, const std::string& expectedTreeBlake3,
                         GitFetch fetch) -> std::expected<std::filesystem::path, Error>;
// Retain an immutable version while another resolver refreshes this checkout.
auto FindRegistryOrigin(const std::filesystem::path& root) -> std::shared_ptr<const RegistryOrigin>;

// Deterministic .tar.gz builder & strict bounded extractor.
[[nodiscard]]
auto TryPackPackageTarGz(const std::filesystem::path& packageRoot) -> std::expected<PackedArchive, Error>;
[[nodiscard]]
auto TryUnpackVerifiedTarGz(const std::vector<uint8_t>& bytes, const std::filesystem::path& stagingDir)
    -> std::expected<void, Error>;

// CLI auth / publish / yank / owner operations.
[[nodiscard]]
auto TryRegistryWhoami(const RegistryConfig& cfg, const std::string& token) -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryRegistryLoginBrowser(const RegistryConfig& cfg) -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryRegistryLoginDevice(const RegistryConfig& cfg) -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryRegistryPublish(const std::filesystem::path& projectRoot, const std::string& registryOpt, bool dryRun,
                        bool allowDirty) -> std::expected<PublishSummary, Error>;
[[nodiscard]]
auto TryRegistryYank(const RegistryConfig& cfg, const std::string& pkgName, const std::string& version, bool undo,
                     const std::string& reason) -> std::expected<void, Error>;
[[nodiscard]]
auto TryRegistryOwners(const RegistryConfig& cfg, const std::string& pkgName)
    -> std::expected<std::vector<std::pair<std::string, std::string>>, Error>;
[[nodiscard]]
auto TryRegistryOwnerMutate(const RegistryConfig& cfg, const std::string& pkgName, const std::string& githubLogin,
                            bool add) -> std::expected<void, Error>;

// Helpers exposed for testing or unit verification of archive/index helpers cleanly.
struct RegistryMemoState;

// Scoped memoization guard for a single resolver pass: deduplicates verified checkouts
// (and BLAKE3 tree hashes) and sparse index fetches across ReadLockedGraph, ResolveFreshGraph,
// and ReadPackage without retaining global mutable state across snapshots/commands.
struct ScopedRegistryMemo
{
    ScopedRegistryMemo();
    ~ScopedRegistryMemo();
    ScopedRegistryMemo(const ScopedRegistryMemo&) = delete;
    auto operator=(const ScopedRegistryMemo&) -> ScopedRegistryMemo& = delete;
    ScopedRegistryMemo(ScopedRegistryMemo&&) = delete;
    auto operator=(ScopedRegistryMemo&&) -> ScopedRegistryMemo& = delete;

private:
    RegistryMemoState* m_Prev = nullptr;
    std::unique_ptr<RegistryMemoState> m_Owned;
};

} // namespace Agni::Project
