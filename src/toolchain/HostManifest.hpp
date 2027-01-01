#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Toolchain
{

inline constexpr int64_t k_HostManifestSchemaVersion = 1;
inline constexpr int64_t k_HostInventorySchemaVersion = 1;

enum class ToolchainErrorReason : uint8_t
{
    ManifestInvalid,
    ManifestMissing,
    InventoryInvalid,
    InventoryMismatch,
    UnsupportedSchema,
    UnsupportedFeature,
    PathInvalid,
    CaseCollision,
    BrokenInstallation,
    InvalidMode,
    InvalidOverride,
    ToolMissing,
    SdkMissing,
    SdkMismatch,
    SdkInvalid,
    TargetUnknown,
    TargetUnsupported,
    RunnerMissing,
    IoError
};

[[nodiscard]]
auto ToolchainErrorReasonCode(ToolchainErrorReason reason) noexcept -> std::string_view;

struct ToolchainError
{
    ToolchainErrorReason m_Reason = ToolchainErrorReason::ManifestInvalid;
    std::string m_Message;
    std::string m_Source;
    std::string m_Role;
    std::string m_Detail;

    [[nodiscard]]
    auto ReasonCode() const noexcept -> std::string_view
    {
        return ToolchainErrorReasonCode(m_Reason);
    }

    auto operator==(const ToolchainError&) const -> bool = default;
};

struct HostIdentityInfo
{
    std::string m_Os;
    std::string m_Arch;

    auto operator==(const HostIdentityInfo&) const -> bool = default;
};

struct HostLlvmInfo
{
    std::string m_Version;
    std::string m_ResourceDir;

    auto operator==(const HostLlvmInfo&) const -> bool = default;
};

struct HostToolsMap
{
    std::string m_Llvm;
    std::string m_Clang;
    std::string m_LldElf;
    std::string m_LldCoff;
    std::string m_LldMinGW;
    std::string m_Ar;
    std::string m_Libclang;
    std::string m_Symbolizer;
    std::string m_Profdata;
    std::string m_Cov;

    auto operator==(const HostToolsMap&) const -> bool = default;
};

struct HostInventoryRef
{
    std::string m_Path;
    std::string m_Sha256;

    auto operator==(const HostInventoryRef&) const -> bool = default;
};

struct HostTargetRef
{
    std::string m_Profile;
    std::string m_Manifest;
    std::string m_Sha256;

    auto operator==(const HostTargetRef&) const -> bool = default;
};

struct HostManifest
{
    int64_t m_Schema = 0;
    std::string m_Id;
    std::string m_CompilerBuildId;
    HostIdentityInfo m_Host;
    std::string m_Mode;
    std::string m_DefaultProfile;
    HostLlvmInfo m_Llvm;
    HostToolsMap m_Tools;
    HostInventoryRef m_Inventory;
    std::vector<int64_t> m_SdkSchemas;
    std::vector<int64_t> m_RuntimeAbis;
    std::vector<std::string> m_Features;
    std::vector<std::string> m_MandatoryFeatures;
    std::vector<HostTargetRef> m_Targets;

    auto operator==(const HostManifest&) const -> bool = default;
};

struct HostInventoryEntry
{
    std::string m_Path;
    uint64_t m_SizeBytes = 0;
    std::string m_Sha256;
    std::string m_Role;
    bool m_Executable = false;
    std::string m_Component;
    std::optional<std::string> m_Machine;

    auto operator==(const HostInventoryEntry&) const -> bool = default;
};

struct HostInventory
{
    int64_t m_Schema = 0;
    std::vector<HostInventoryEntry> m_Files;

    auto operator==(const HostInventory&) const -> bool = default;
};

// Self-contained FIPS 180-4 SHA-256 helpers (lowercase 64-hex).
[[nodiscard]]
auto ComputeSha256Hex(std::string_view bytes) -> std::string;

[[nodiscard]]
auto ComputeFileSha256Hex(const std::filesystem::path& path) -> std::expected<std::string, ToolchainError>;

// UTF-8 path conversion helpers safe across spaces and non-ASCII paths.
[[nodiscard]]
auto Utf8PathToString(const std::filesystem::path& path) -> std::string;

[[nodiscard]]
auto StringToUtf8Path(std::string_view utf8) -> std::filesystem::path;

// Validates a portable POSIX relative path inside a distribution root.
// Rejects empty, leading '/', backslashes, drive letters, '.', '..', control chars,
// illegal Windows chars, trailing spaces/dots, and Windows reserved device names.
[[nodiscard]]
auto ValidateHostRelativePath(std::string_view rawPath) -> std::expected<std::string, ToolchainError>;

[[nodiscard]]
auto IsSupportedHostFeature(std::string_view feature) noexcept -> bool;

// Parses and strictly validates `toolchain.json` schema v1.
[[nodiscard]]
auto ParseHostManifest(std::string_view jsonText) -> std::expected<HostManifest, ToolchainError>;

// Parses and strictly validates `host-files.json` schema v1.
[[nodiscard]]
auto ParseHostInventory(std::string_view jsonText, std::string_view inventoryPath = "host-files.json")
    -> std::expected<HostInventory, ToolchainError>;

// Verifies the entire host file inventory against disk under `root`.
// Rejects missing files, extra files, size/hash mismatches, symlinks/reparse points,
// and mismatched bound target SDK manifest digests.
[[nodiscard]]
auto VerifyHostInventory(const std::filesystem::path& root, const HostManifest& manifest,
                         const HostInventory& inventory, std::string_view rawInventoryBytes = {})
    -> std::expected<void, ToolchainError>;

[[nodiscard]]
auto LoadAndVerifyHostInventory(const std::filesystem::path& root, const HostManifest& manifest)
    -> std::expected<HostInventory, ToolchainError>;

} // namespace Agni::Toolchain
