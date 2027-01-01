#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Cli
{

enum class InstalledSdkSource
{
    Bundled,
    UserStore
};

[[nodiscard]]
auto InstalledSdkSourceName(InstalledSdkSource source) noexcept -> std::string_view;

struct InstalledSdkEntry
{
    std::string m_Profile;
    std::string m_Id;
    std::string m_ManifestId;
    InstalledSdkSource m_Source = InstalledSdkSource::UserStore;
    bool m_Active = false;
    bool m_Verified = false;
    bool m_Compatible = true;
    std::filesystem::path m_Path;
    std::string m_RuntimeAbi;
    std::string m_ToolchainId;
    std::string m_Triple;
};

struct ActiveSdkRef
{
    std::string m_Profile;
    std::string m_ContentId;
    std::string m_ToolchainId;
    std::string m_RuntimeAbi;
    std::string m_ManifestId;
    std::string m_Triple;
    std::filesystem::path m_Path;
};

struct TargetStoreError
{
    std::string m_Reason;
    std::string m_Detail;
    std::string m_Remediation;
};

struct SdkImportLimits
{
    std::uint64_t m_MaxCompressedBytes = std::uint64_t{512} * 1024 * 1024;
    std::uint64_t m_MaxExpandedBytes = std::uint64_t{2} * 1024 * 1024 * 1024;
    std::size_t m_MaxEntries = 50000;
    std::uint64_t m_MaxFileBytes = std::uint64_t{256} * 1024 * 1024;
    std::size_t m_MaxPathDepth = 32;
};

// RAII reader lease file (`<agni_home>/sdks/<profile>/leases/<pid>-<nonce>.lease`).
// Prevents concurrent removal of an SDK directory while a build or doctor probe uses it.
class SdkReaderLease
{
public:
    SdkReaderLease() noexcept = default;
    ~SdkReaderLease();
    SdkReaderLease(const SdkReaderLease&) = delete;
    auto operator=(const SdkReaderLease&) -> SdkReaderLease& = delete;
    SdkReaderLease(SdkReaderLease&& other) noexcept;
    auto operator=(SdkReaderLease&& other) noexcept -> SdkReaderLease&;

    [[nodiscard]]
    auto Active() const noexcept -> bool
    {
        return !m_LeasePath.empty();
    }
    [[nodiscard]]
    auto LeasePath() const noexcept -> const std::filesystem::path&
    {
        return m_LeasePath;
    }
    [[nodiscard]]
    auto ContentId() const noexcept -> const std::string&
    {
        return m_ContentId;
    }
    void Release() noexcept;

private:
    SdkReaderLease(std::filesystem::path leasePath, std::string contentId) noexcept
        : m_LeasePath(std::move(leasePath)), m_ContentId(std::move(contentId))
    {
    }
    friend auto AcquireSdkReaderLease(const std::filesystem::path& agniHome, std::string_view profile,
                                      std::string_view contentId) -> std::expected<SdkReaderLease, TargetStoreError>;
    std::filesystem::path m_LeasePath;
    std::string m_ContentId;
};

[[nodiscard]]
auto ResolveDefaultAgniHome() -> std::filesystem::path;

[[nodiscard]]
auto ValidateSdkProfileName(std::string_view profile) noexcept -> bool;

[[nodiscard]]
auto ValidateSdkContentId(std::string_view contentId) noexcept -> bool;

// Pure read-only lookup of `<agni_home>/sdks/<profile>/active.json`.
// Never creates directories, acquires locks, or mutates files; safe on read-only or absent homes.
[[nodiscard]]
auto ResolveActiveUserSdk(const std::filesystem::path& agniHome, std::string_view profile,
                          std::string_view activeToolchainId = {}) -> std::optional<ActiveSdkRef>;

// Lists bundled and user-installed local SDKs with ZERO network calls.
[[nodiscard]]
auto ListLocalSdks(const std::filesystem::path& agniHome, const std::filesystem::path& bundledTargetsDir,
                   std::string_view activeToolchainId = {}) -> std::vector<InstalledSdkEntry>;

// Validates manifest + complete SHA-256 inventory of an SDK directory and computes
// its deterministic immutable content-id.
[[nodiscard]]
auto VerifyAndHashSdkTree(const std::filesystem::path& sdkDir, std::string_view profile,
                          std::string_view expectedRuntimeAbi, std::string& outContentId,
                          std::string& outManifestId, std::string& outRuntimeAbi, std::string& outTriple)
    -> std::expected<void, TargetStoreError>;

// Imports an offline bundle (directory, `.tar.gz`, `.tgz`, or `.zip`) into
// `<agni_home>/sdks/<profile>/<content-id>/` and atomically activates `active.json`.
// Fails cleanly and removes staging on any validation, extraction, or I/O error,
// leaving any prior active SDK intact.
[[nodiscard]]
auto ImportOfflineSdkBundle(const std::filesystem::path& agniHome, std::string_view profile,
                            const std::filesystem::path& bundlePath, std::string_view expectedRuntimeAbi = {},
                            std::string_view activeToolchainId = {}, const SdkImportLimits& limits = {})
    -> std::expected<InstalledSdkEntry, TargetStoreError>;

// Re-verifies an already-installed immutable SDK and atomically updates `active.json`.
[[nodiscard]]
auto ActivateTargetSdk(const std::filesystem::path& agniHome, std::string_view profile, std::string_view contentId,
                       std::string_view activeToolchainId = {}) -> std::expected<InstalledSdkEntry, TargetStoreError>;

// Removes an optional user-installed SDK generation. Refuses bundled SDKs, refuses
// ambiguous multi-version removal without an explicit id, and refuses to remove an SDK
// held by any live reader lease.
[[nodiscard]]
auto RemoveTargetSdk(const std::filesystem::path& agniHome, const std::filesystem::path& bundledTargetsDir,
                     std::string_view profile, std::string_view contentIdOrEmpty, bool force = false)
    -> std::expected<std::string, TargetStoreError>;

// Acquires a reader lease file preventing concurrent removal of `contentId`.
[[nodiscard]]
auto AcquireSdkReaderLease(const std::filesystem::path& agniHome, std::string_view profile, std::string_view contentId)
    -> std::expected<SdkReaderLease, TargetStoreError>;

// Read-only count of live reader leases holding `contentId`.
[[nodiscard]]
auto CountActiveSdkLeases(const std::filesystem::path& agniHome, std::string_view profile, std::string_view contentId)
    -> std::size_t;

// Removes leftover staging directories under `<agni_home>/sdks/.staging/`.
// Never touches published SDK directories or active pointers.
[[nodiscard]]
auto CleanupInterruptedStaging(const std::filesystem::path& agniHome) -> std::size_t;

} // namespace Agni::Cli
