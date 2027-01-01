#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"
#include "target/TargetPlan.hpp"

namespace Agni
{

inline constexpr int64_t k_TargetSdkSchemaVersion = 1;
inline constexpr int64_t k_TargetSdkSchemaVersionV2 = 2;
inline constexpr int64_t k_TargetSdkRuntimeAbiVersion = 1;

struct TargetSdkRuntimeVariant
{
    RuntimeVariantKind m_Kind = RuntimeVariantKind::O0;
    std::string m_Name;
    std::string m_Path;
    std::string m_Sha256;
    bool m_IsPic = false;
};

struct TargetSdkBuiltins
{
    std::string m_Path;
    std::string m_Sha256;
    bool m_IsPic = false;
};

struct TargetSdkInventoryEntry
{
    std::string m_Path;
    std::string m_Kind; // "file" or "symlink"
    uint64_t m_SizeBytes = 0;
    std::string m_Sha256;
    std::string m_LinkTarget;
};

struct TargetSdkInventory
{
    int64_t m_Schema = 0;
    std::vector<TargetSdkInventoryEntry> m_Entries;
};

struct TargetSdkManifest
{
    int64_t m_Schema = 0;
    std::string m_Id;
    std::string m_Profile;
    std::string m_Triple;
    std::string m_Abi;
    std::string m_Libc;
    std::string m_Environment;
    std::string m_Cpu;
    std::string m_ObjectFormat;
    std::string m_LinkRecipe;
    std::string m_Sysroot;
    std::string m_Interpreter;
    std::vector<std::string> m_IncludeRoots;
    std::vector<std::string> m_LibraryRoots;
    std::string m_VendorCatalogPath;
    std::string m_VendorCatalogMode;
    std::vector<std::string> m_CrtStartup;
    std::vector<std::string> m_ImportLibs;
    std::string m_RuntimeAbi;
    std::vector<TargetSdkRuntimeVariant> m_RuntimeVariants;
    TargetSdkBuiltins m_Builtins;
    std::string m_InventoryPath;
    std::string m_InventorySha256;
    std::string m_SdkVersion;
    std::vector<std::string> m_MandatoryExtensions;
    std::vector<std::string> m_OptionalExtensions;
};

// Pure string/data validators (NO filesystem, NO platform, NO LLVM).

[[nodiscard]]
auto IsValidSha256Hex(std::string_view hex) noexcept -> bool;

// Validates a portable SDK-relative POSIX path: rejects empty, leading '/', backslashes,
// drive letters, control chars, `..`/`.` segments, empty segments, Windows reserved names,
// trailing spaces/dots, and illegal Windows filename characters.
[[nodiscard]]
auto ValidateSdkRelativePath(std::string_view rawPath) -> std::expected<std::string, TargetError>;

// ASCII lowercase path fold for cross-platform case-collision detection (Windows NTFS).
[[nodiscard]]
auto FoldPathForWindowsCollision(std::string_view path) -> std::string;

// Verifies a symlink at `linkPath` with target `linkTarget` stays strictly inside SDK root.
// Rejects absolute targets, drive letters, backslashes, and intermediate `..` escapes.
[[nodiscard]]
auto ValidateSymlinkTargetInsideRoot(std::string_view linkPath, std::string_view linkTarget)
    -> std::expected<std::string, TargetError>;

// Rejects exact duplicate paths and Windows ASCII case-folding collisions.
[[nodiscard]]
auto CheckPathCaseCollisions(std::span<const std::string> paths) -> std::expected<void, TargetError>;

// Parses and validates `target-sdk.json` schema v1 or v2.
// Rejects duplicate keys anywhere in JSON, unsupported mandatory extensions, invalid paths,
// case collisions, and malformed sha256 digests.
[[nodiscard]]
auto ParseTargetSdkManifest(std::string_view jsonText) -> std::expected<TargetSdkManifest, TargetError>;

// Parses and validates `files.json` inventory schema v1.
// Rejects duplicate keys, invalid paths, escaping symlinks, case collisions, and file/dir conflicts.
[[nodiscard]]
auto ParseTargetSdkInventory(std::string_view jsonText) -> std::expected<TargetSdkInventory, TargetError>;

// Validates parsed manifest against expected target tuple, optional runtime ABI,
// optional required runtime variant (never falling back), and optional parsed inventory.
[[nodiscard]]
auto ValidateManifestForTarget(const TargetSdkManifest& manifest, const TargetDescription& target,
                               std::optional<RuntimeVariantKind> requiredVariant = std::nullopt,
                               std::string_view expectedRuntimeAbi = "1", const TargetSdkInventory* inventory = nullptr)
    -> std::expected<void, TargetError>;

// Looks up an exact runtime variant in `manifest`; returns nullopt if absent.
[[nodiscard]]
auto FindManifestRuntimeVariant(const TargetSdkManifest& manifest, RuntimeVariantKind variant) noexcept
    -> const TargetSdkRuntimeVariant*;

} // namespace Agni
