#pragma once

// Release authentication, real RFC 8032 Ed25519 + SHA-256/SHA-512 primitives,
// TUF-style trust metadata verification, root rotation, expiry/rollback checks,
// and offline durability state. Zero external cryptographic library dependencies.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Toolchain
{

inline constexpr int64_t k_TrustMetadataSchemaVersion = 1;

enum class TrustErrorReason
{
    InvalidJson,
    DuplicateKey,
    UnsupportedSchema,
    InvalidTimestamp,
    InvalidDigest,
    InvalidKey,
    InvalidSignature,
    ThresholdNotMet,
    VersionRollback,
    MetadataExpired,
    RootRotationInvalid,
    UntrustedRoot,
    ChannelMismatch,
    CompatibilityMismatch,
    TargetNotFound,
    DigestMismatch,
    SizeMismatch,
    OfflineMetadataExpired,
    AutomatedAcquisitionDisabled,
    IoError,
};

struct TrustError
{
    TrustErrorReason m_Reason = TrustErrorReason::InvalidJson;
    std::string m_Message;
};

// Pure-C++ FIPS 180-4 SHA-256 and SHA-512 digests.
[[nodiscard]]
auto Sha256(std::span<const uint8_t> data) -> std::array<uint8_t, 32>;

[[nodiscard]]
auto Sha256Hex(std::span<const uint8_t> data) -> std::string;

[[nodiscard]]
auto Sha512(std::span<const uint8_t> data) -> std::array<uint8_t, 64>;

// Pure-C++ RFC 8032 §5.1.7 Ed25519 signature verification (strict canonical R, A, S < L).
[[nodiscard]]
auto VerifyEd25519Signature(const std::array<uint8_t, 32>& publicKey, std::span<const uint8_t> message,
                            const std::array<uint8_t, 64>& signature) noexcept -> bool;

// Deterministic TUF-style Ed25519 key ID: lowercase SHA-256 hex of canonical key JSON.
[[nodiscard]]
auto ComputeEd25519KeyId(const std::array<uint8_t, 32>& publicKey) -> std::string;

// Strict ISO-8601 UTC timestamp parser ("YYYY-MM-DDTHH:MM:SSZ" -> Unix epoch seconds).
[[nodiscard]]
auto ParseIso8601Utc(std::string_view timestamp) -> std::expected<int64_t, TrustError>;

// Strict lowercase hex decoding helper.
[[nodiscard]]
auto DecodeLowerHex(std::string_view hex, std::span<uint8_t> out) noexcept -> bool;

struct TrustKey
{
    std::string m_KeyId;
    std::string m_KeyType; // "ed25519"
    std::array<uint8_t, 32> m_PublicKey{};
};

struct RolePolicy
{
    std::vector<std::string> m_KeyIds;
    uint32_t m_Threshold = 1;
};

struct TrustSignature
{
    std::string m_KeyId;
    std::array<uint8_t, 64> m_Signature{};
};

struct TrustedRootMetadata
{
    int64_t m_Schema = 0;
    std::string m_Type;
    uint64_t m_Version = 0;
    int64_t m_ExpiresUtc = 0;
    std::string m_ExpiresIso;
    std::string m_Channel;
    std::map<std::string, TrustKey, std::less<>> m_Keys;
    RolePolicy m_RootRole;
    RolePolicy m_TargetsRole;
    RolePolicy m_SnapshotRole;
    RolePolicy m_TimestampRole;
    std::vector<TrustSignature> m_Signatures;
    std::string m_CanonicalSignedBytes;
};

struct TargetReleaseRecord
{
    std::string m_TargetName;
    std::string m_Channel;
    uint64_t m_Sequence = 0;
    std::string m_Version;
    std::string m_Flavor;
    std::string m_Host;
    std::string m_TargetProfile;
    std::string m_RuntimeAbi;
    std::vector<std::string> m_CompatibleCompilerVersions;
    uint64_t m_LengthBytes = 0;
    std::string m_Sha256;
    std::string m_ImmutableUrl;
};

struct ReleaseTargetsMetadata
{
    int64_t m_Schema = 0;
    std::string m_Type;
    uint64_t m_Version = 0;
    int64_t m_ExpiresUtc = 0;
    std::string m_ExpiresIso;
    std::string m_Channel;
    std::vector<TargetReleaseRecord> m_Targets;
    std::vector<TrustSignature> m_Signatures;
    std::string m_CanonicalSignedBytes;
};

struct TrustState
{
    bool m_HasTrustedRoot = false;
    std::string m_Channel;
    uint64_t m_RootVersion = 0;
    int64_t m_RootExpiresUtc = 0;
    uint64_t m_TargetsVersion = 0;
    int64_t m_TargetsExpiresUtc = 0;
    std::string m_LastTrustedRootJson;
    std::string m_LastTrustedTargetsJson;
    std::vector<std::string> m_InstalledVerifiedTargetIds;

    [[nodiscard]]
    auto AutomatedAcquisitionEnabled() const noexcept -> bool
    {
        return m_HasTrustedRoot;
    }

    [[nodiscard]]
    auto CanUseInstalledOffline(std::string_view targetId) const noexcept -> bool;
};

struct TargetQuery
{
    std::string_view m_Channel;
    std::string_view m_Host;
    std::string_view m_Flavor;
    std::string_view m_TargetProfile;
    std::string_view m_RuntimeAbi;
    std::string_view m_CompilerVersion;
};

// Parses and validates metadata syntax & canonical signed bytes (does NOT verify trust chain).
[[nodiscard]]
auto ParseTrustedRootMetadata(std::string_view rootJson) -> std::expected<TrustedRootMetadata, TrustError>;

[[nodiscard]]
auto ParseReleaseTargetsMetadata(std::string_view targetsJson) -> std::expected<ReleaseTargetsMetadata, TrustError>;

class TrustStore
{
public:
    TrustStore() = default;

    [[nodiscard]]
    auto State() const noexcept -> const TrustState&
    {
        return m_State;
    }

    [[nodiscard]]
    auto AutomatedAcquisitionEnabled() const noexcept -> bool
    {
        return m_State.AutomatedAcquisitionEnabled();
    }

    [[nodiscard]]
    auto IsMetadataStale(int64_t nowUtc) const noexcept -> bool;

    // Provisions an initial self-signed root metadata (must satisfy its own root threshold and be unexpired).
    [[nodiscard]]
    auto ProvisionInitialRoot(std::string_view rootJson, int64_t nowUtc) -> std::expected<void, TrustError>;

    // Rotates root N -> N+1: requires version == N+1, same channel, unexpired, and threshold signatures
    // from BOTH root N AND root N+1.
    [[nodiscard]]
    auto RotateRoot(std::string_view nextRootJson, int64_t nowUtc) -> std::expected<void, TrustError>;

    // Verifies release targets metadata against active root (unexpired root, threshold of targets role,
    // matching channel, monotonic version, unexpired targets).
    [[nodiscard]]
    auto VerifyAndUpdateTargets(std::string_view targetsJson, int64_t nowUtc)
        -> std::expected<ReleaseTargetsMetadata, TrustError>;

    // Resolves a compatible target under fresh unexpired metadata. Refuses stale/unprovisioned state.
    [[nodiscard]]
    auto ResolveCompatibleTarget(const TargetQuery& query, int64_t nowUtc) const
        -> std::expected<TargetReleaseRecord, TrustError>;

    // Verifies exact archive length and SHA-256 digest against authenticated target record.
    [[nodiscard]]
    auto VerifyArtifactBytes(const TargetReleaseRecord& record, std::span<const uint8_t> artifactBytes) const
        -> std::expected<void, TrustError>;

    void RecordInstalledVerified(std::string targetId);

    // Offline durability: returns true for previously verified installed artifacts even after expiry.
    [[nodiscard]]
    auto CheckInstalledOffline(std::string_view targetId, int64_t nowUtc) const noexcept -> bool;

    [[nodiscard]]
    auto SaveStateJson() const -> std::string;

    [[nodiscard]]
    static auto LoadStateJson(std::string_view jsonText) -> std::expected<TrustStore, TrustError>;

private:
    TrustState m_State;
    std::optional<TrustedRootMetadata> m_Root;
    std::optional<ReleaseTargetsMetadata> m_Targets;
};

} // namespace Agni::Toolchain
