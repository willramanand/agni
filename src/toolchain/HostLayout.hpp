#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "toolchain/HostManifest.hpp"

namespace Agni::Toolchain
{

using EnvMap = std::map<std::string, std::string, std::less<>>;

enum class ToolchainMode : uint8_t
{
    Bundled,
    System,
    Development
};

[[nodiscard]]
auto ToolchainModeName(ToolchainMode mode) noexcept -> std::string_view;

[[nodiscard]]
auto ParseToolchainMode(std::string_view text) -> std::expected<ToolchainMode, ToolchainError>;

enum class ToolProvenance : uint8_t
{
    None,
    Bundled,
    Custom,
    System,
    Development
};

[[nodiscard]]
auto ToolProvenanceName(ToolProvenance provenance) noexcept -> std::string_view;

enum class ToolRole : uint8_t
{
    Llvm,
    Libclang,
    Clang,
    LldElf,
    LldCoff,
    LldMinGW,
    Ar,
    Symbolizer,
    Profdata,
    Cov
};

[[nodiscard]]
auto ToolRoleName(ToolRole role) noexcept -> std::string_view;

[[nodiscard]]
auto ToolRoleEnvVar(ToolRole role) noexcept -> std::string_view;

struct ResolvedTool
{
    ToolRole m_Role = ToolRole::Llvm;
    std::filesystem::path m_Path;
    ToolProvenance m_Provenance = ToolProvenance::None;
    std::string m_EnvSource;
    uint64_t m_SizeBytes = 0;
    int64_t m_MtimeNs = 0;

    [[nodiscard]]
    auto Empty() const noexcept -> bool
    {
        return m_Path.empty();
    }

    auto operator==(const ResolvedTool&) const -> bool = default;
};

struct HostToolSet
{
    ResolvedTool m_Llvm;
    ResolvedTool m_Libclang;
    ResolvedTool m_Clang;
    ResolvedTool m_LldElf;
    ResolvedTool m_LldCoff;
    ResolvedTool m_LldMinGW;
    ResolvedTool m_Ar;
    ResolvedTool m_Symbolizer;
    ResolvedTool m_Profdata;
    ResolvedTool m_Cov;
    std::filesystem::path m_ResourceDir;
    ToolProvenance m_ResourceDirProvenance = ToolProvenance::None;

    [[nodiscard]]
    auto Find(ToolRole role) const noexcept -> const ResolvedTool&;
    [[nodiscard]]
    auto FindMutable(ToolRole role) noexcept -> ResolvedTool&;
};

struct HostLayout
{
    ToolchainMode m_Mode = ToolchainMode::System;
    bool m_BuildFlavorPortable = false;
    std::filesystem::path m_ExecutablePath;
    std::filesystem::path m_Root;
    std::filesystem::path m_ManifestPath;
    std::optional<HostManifest> m_Manifest;
    std::string m_ManifestSha256;
    std::filesystem::path m_DevBuildDir;
    std::filesystem::path m_StdlibRoot;
    std::filesystem::path m_TargetsRoot;
    std::filesystem::path m_DefaultResourceDir;
    std::filesystem::path m_HomeDir;
    bool m_ExplicitModeOverride = false;
    std::string m_ModeSource;
};

// Resolves canonical physical executable path and toolchain root once (following CLI symlinks,
// supporting spaces and Unicode, never searching upward from CWD).
// Returns {canonicalExecutable, canonicalRoot}.
[[nodiscard]]
auto ResolveCanonicalRoot(const std::filesystem::path& executablePath)
    -> std::expected<std::pair<std::filesystem::path, std::filesystem::path>, ToolchainError>;

// Detects the active HostLayout for `executablePath`.
// - If `envOverride` is non-null, reads `AGNI_TOOLCHAIN_MODE` / `AGNI_HOME` / `HOME` / `USERPROFILE`
//   from it without touching process-global environment.
// - In portable flavor (`buildFlavorPortable == true`), a missing `toolchain.json` under Bundled mode
//   returns `ToolchainErrorReason::BrokenInstallation` (never silently downgrades to System).
[[nodiscard]]
auto DetectHostLayout(const std::filesystem::path& executablePath, bool buildFlavorPortable,
                      const std::filesystem::path& devBuildDir = {}, const EnvMap* envOverride = nullptr)
    -> std::expected<HostLayout, ToolchainError>;

// Resolves an explicit absolute tool override env var, preserving multicall leaf basenames
// (`ld.lld`, `lld-link`, `llvm-ar`). Fails deterministically on relative, empty, or absent paths.
[[nodiscard]]
auto ResolveExplicitOverride(ToolRole role, std::string_view envVar, std::string_view rawValue)
    -> std::expected<ResolvedTool, ToolchainError>;

// Resolves a single host tool using strict provider isolation:
// 1. Explicit env override (`AGNI_LLVM_LIBRARY`, `AGNI_LIBCLANG`, `AGNI_CLANG`, `AGNI_LLD`,
//    `AGNI_LLVM_AR`, `AGNI_LLVM_SYMBOLIZER`, `AGNI_LLVM_PROFDATA`, `AGNI_LLVM_COV`).
// 2. Provider lookup (Bundled manifest only, Development build path only, or explicit System).
// Never silently falls back across providers.
[[nodiscard]]
auto ResolveHostTool(const HostLayout& layout, ToolRole role, const EnvMap& env,
                     const std::filesystem::path& devPath = {}) -> std::expected<ResolvedTool, ToolchainError>;

// Resolves Clang resource directory under the active provider (without falling back across providers).
[[nodiscard]]
auto ResolveResourceDir(const HostLayout& layout, const ResolvedTool& clangTool,
                        const std::filesystem::path& devResourceDir = {},
                        const ResolvedTool& libclangTool = {})
    -> std::expected<std::pair<std::filesystem::path, ToolProvenance>, ToolchainError>;

} // namespace Agni::Toolchain
