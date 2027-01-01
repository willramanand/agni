#include "toolchain/HostLayout.hpp"

#include <charconv>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni::Toolchain
{
namespace
{

constexpr size_t k_MaxManifestBytes = size_t{4} * 1024 * 1024;

[[nodiscard]]
auto MakeLayoutError(ToolchainErrorReason reason, std::string message, std::string_view source = {},
                     std::string_view role = {}, std::string_view detail = {}) -> std::unexpected<ToolchainError>
{
    return std::unexpected(
        ToolchainError{reason, std::move(message), std::string(source), std::string(role), std::string(detail)});
}

[[nodiscard]]
auto LookupEnv(const EnvMap* envOverride, const char* key) -> std::optional<std::string>
{
    if (envOverride != nullptr)
    {
        const auto k_It = envOverride->find(key);
        if (k_It == envOverride->end())
        {
            return std::nullopt;
        }
        return k_It->second;
    }
    const auto k_Res = TryEnvironmentValue(key);
    if (!k_Res || !*k_Res)
    {
        return std::nullopt;
    }
    return **k_Res;
}

[[nodiscard]]
auto CanonicalizePreservingLeaf(const std::filesystem::path& path)
    -> std::expected<std::filesystem::path, ToolchainError>
{
    if (path.empty() || !path.is_absolute())
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               "tool path must be absolute: '" + Utf8PathToString(path) + "'", {}, {},
                               Utf8PathToString(path));
    }
    std::error_code ec;
    const std::filesystem::file_status k_Status = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::exists(k_Status) || !std::filesystem::is_regular_file(k_Status))
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               "tool path does not exist or is not a regular file: '" + Utf8PathToString(path) + "'",
                               {}, {}, Utf8PathToString(path));
    }
    const std::filesystem::path k_ParentCanon = std::filesystem::canonical(path.parent_path(), ec);
    if (ec || !k_ParentCanon.is_absolute())
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               "cannot resolve parent directory for tool path: '" + Utf8PathToString(path) + "'", {},
                               {}, Utf8PathToString(path));
    }
    // Preserve leaf filename so multicall binaries (ld.lld, lld-link, llvm-ar) keep argv[0].
    return k_ParentCanon / path.filename();
}

void PopulateToolMetadata(ResolvedTool& tool)
{
    if (const auto k_Stat = QueryFileStat(tool.m_Path))
    {
        tool.m_SizeBytes = k_Stat->m_Size;
        tool.m_MtimeNs = k_Stat->m_MtimeNs;
    }
}

[[nodiscard]]
auto ManifestToolRelPath(const HostManifest& manifest, ToolRole role) noexcept -> std::string_view
{
    switch (role)
    {
    case ToolRole::Llvm:
        return manifest.m_Tools.m_Llvm;
    case ToolRole::Libclang:
        return manifest.m_Tools.m_Libclang;
    case ToolRole::Clang:
        return manifest.m_Tools.m_Clang;
    case ToolRole::LldElf:
        return manifest.m_Tools.m_LldElf;
    case ToolRole::LldCoff:
        return manifest.m_Tools.m_LldCoff;
    case ToolRole::LldMinGW:
        return manifest.m_Tools.m_LldMinGW;
    case ToolRole::Ar:
        return manifest.m_Tools.m_Ar;
    case ToolRole::Symbolizer:
        return manifest.m_Tools.m_Symbolizer;
    case ToolRole::Profdata:
        return manifest.m_Tools.m_Profdata;
    case ToolRole::Cov:
        return manifest.m_Tools.m_Cov;
    }
    return {};
}

[[nodiscard]]
auto IsPathInsideRoot(const std::filesystem::path& candidate, const std::filesystem::path& root) -> bool
{
    auto candIt = candidate.begin();
    auto rootIt = root.begin();
    for (; rootIt != root.end(); ++rootIt, ++candIt)
    {
        if (candIt == candidate.end() || *candIt != *rootIt)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto SystemToolCandidateName(ToolRole role) noexcept -> std::pair<const char*, const char*>
{
    switch (role)
    {
    case ToolRole::Llvm:
        return {"LLVM-C.dll", "libLLVM.so"};
    case ToolRole::Libclang:
        return {"libclang.dll", "libclang.so"};
    case ToolRole::Clang:
        return {"clang.exe", "clang"};
    case ToolRole::LldElf:
        return {"ld.lld.exe", "ld.lld"};
    case ToolRole::LldCoff:
        return {"lld-link.exe", "lld-link"};
    case ToolRole::LldMinGW:
        return {"ld.lld.exe", "ld.lld"};
    case ToolRole::Ar:
        return {"llvm-ar.exe", "llvm-ar"};
    case ToolRole::Symbolizer:
        return {"llvm-symbolizer.exe", "llvm-symbolizer"};
    case ToolRole::Profdata:
        return {"llvm-profdata.exe", "llvm-profdata"};
    case ToolRole::Cov:
        return {"llvm-cov.exe", "llvm-cov"};
    }
    return {"", ""};
}

[[nodiscard]]
auto ProbeSystemTool(ToolRole role, const EnvMap& env) -> std::filesystem::path
{
    const auto [k_WinName, k_PosixName] = SystemToolCandidateName(role);
#ifdef _WIN32
    (void)k_PosixName;
    const auto k_ProgFiles = LookupEnv(&env, "ProgramFiles");
    if (k_ProgFiles && !k_ProgFiles->empty())
    {
        const std::filesystem::path k_Candidate =
            StringToUtf8Path(*k_ProgFiles) / "LLVM" / "bin" / k_WinName;
        if (const auto k_Canon = CanonicalizePreservingLeaf(k_Candidate))
        {
            return *k_Canon;
        }
    }
#elif defined(__linux__)
    (void)k_WinName;
    (void)env;
    const bool k_IsLib = (role == ToolRole::Llvm || role == ToolRole::Libclang);
    const std::filesystem::path k_Dir = k_IsLib ? std::filesystem::path("/usr/lib/llvm-23/lib")
                                                : std::filesystem::path("/usr/lib/llvm-23/bin");
    if (const auto k_Canon = CanonicalizePreservingLeaf(k_Dir / k_PosixName))
    {
        return *k_Canon;
    }
    if (!k_IsLib)
    {
        if (const auto k_Canon =
                CanonicalizePreservingLeaf(std::filesystem::path("/usr/bin") / (std::string(k_PosixName) + "-23")))
        {
            return *k_Canon;
        }
    }
    else
    {
        const char* const k_Major = (role == ToolRole::Libclang) ? "libclang-23.so" : "libLLVM-23.so";
        for (const auto& k_SysDir : {k_Dir, std::filesystem::path("/usr/lib/x86_64-linux-gnu"),
                                     std::filesystem::path("/usr/lib")})
        {
            if (const auto k_Canon = CanonicalizePreservingLeaf(k_SysDir / k_Major))
            {
                return *k_Canon;
            }
        }
    }
#else
    (void)k_WinName;
    (void)k_PosixName;
    (void)env;
#endif
    return {};
}

} // namespace

auto ToolchainModeName(ToolchainMode mode) noexcept -> std::string_view
{
    switch (mode)
    {
    case ToolchainMode::Bundled:
        return "bundled";
    case ToolchainMode::System:
        return "system";
    case ToolchainMode::Development:
        return "development";
    }
    return "system";
}

auto ParseToolchainMode(std::string_view text) -> std::expected<ToolchainMode, ToolchainError>
{
    if (text == "bundled")
    {
        return ToolchainMode::Bundled;
    }
    if (text == "system")
    {
        return ToolchainMode::System;
    }
    if (text == "development")
    {
        return ToolchainMode::Development;
    }
    return MakeLayoutError(ToolchainErrorReason::InvalidMode,
                           "invalid AGNI_TOOLCHAIN_MODE value '" + std::string(text) +
                               "' (expected 'bundled', 'system', or 'development')",
                           "AGNI_TOOLCHAIN_MODE", {}, text);
}

auto ToolProvenanceName(ToolProvenance provenance) noexcept -> std::string_view
{
    switch (provenance)
    {
    case ToolProvenance::None:
        return "none";
    case ToolProvenance::Bundled:
        return "bundled";
    case ToolProvenance::Custom:
        return "custom";
    case ToolProvenance::System:
        return "system";
    case ToolProvenance::Development:
        return "development";
    }
    return "none";
}

auto ToolRoleName(ToolRole role) noexcept -> std::string_view
{
    switch (role)
    {
    case ToolRole::Llvm:
        return "llvm";
    case ToolRole::Libclang:
        return "libclang";
    case ToolRole::Clang:
        return "clang";
    case ToolRole::LldElf:
        return "lld-elf";
    case ToolRole::LldCoff:
        return "lld-coff";
    case ToolRole::LldMinGW:
        return "lld-mingw";
    case ToolRole::Ar:
        return "ar";
    case ToolRole::Symbolizer:
        return "symbolizer";
    case ToolRole::Profdata:
        return "profdata";
    case ToolRole::Cov:
        return "cov";
    }
    return "unknown";
}

auto ToolRoleEnvVar(ToolRole role) noexcept -> std::string_view
{
    switch (role)
    {
    case ToolRole::Llvm:
        return "AGNI_LLVM_LIBRARY";
    case ToolRole::Libclang:
        return "AGNI_LIBCLANG";
    case ToolRole::Clang:
        return "AGNI_CLANG";
    case ToolRole::LldElf:
    case ToolRole::LldCoff:
    case ToolRole::LldMinGW:
        return "AGNI_LLD";
    case ToolRole::Ar:
        return "AGNI_LLVM_AR";
    case ToolRole::Symbolizer:
        return "AGNI_LLVM_SYMBOLIZER";
    case ToolRole::Profdata:
        return "AGNI_LLVM_PROFDATA";
    case ToolRole::Cov:
        return "AGNI_LLVM_COV";
    }
    return "";
}

auto HostToolSet::Find(ToolRole role) const noexcept -> const ResolvedTool&
{
    switch (role)
    {
    case ToolRole::Llvm:
        return m_Llvm;
    case ToolRole::Libclang:
        return m_Libclang;
    case ToolRole::Clang:
        return m_Clang;
    case ToolRole::LldElf:
        return m_LldElf;
    case ToolRole::LldCoff:
        return m_LldCoff;
    case ToolRole::LldMinGW:
        return m_LldMinGW;
    case ToolRole::Ar:
        return m_Ar;
    case ToolRole::Symbolizer:
        return m_Symbolizer;
    case ToolRole::Profdata:
        return m_Profdata;
    case ToolRole::Cov:
        return m_Cov;
    }
    std::abort();
}

auto HostToolSet::FindMutable(ToolRole role) noexcept -> ResolvedTool&
{
    switch (role)
    {
    case ToolRole::Llvm:
        return m_Llvm;
    case ToolRole::Libclang:
        return m_Libclang;
    case ToolRole::Clang:
        return m_Clang;
    case ToolRole::LldElf:
        return m_LldElf;
    case ToolRole::LldCoff:
        return m_LldCoff;
    case ToolRole::LldMinGW:
        return m_LldMinGW;
    case ToolRole::Ar:
        return m_Ar;
    case ToolRole::Symbolizer:
        return m_Symbolizer;
    case ToolRole::Profdata:
        return m_Profdata;
    case ToolRole::Cov:
        return m_Cov;
    }
    std::abort();
}

auto ResolveCanonicalRoot(const std::filesystem::path& executablePath)
    -> std::expected<std::pair<std::filesystem::path, std::filesystem::path>, ToolchainError>
{
    if (executablePath.empty())
    {
        return MakeLayoutError(ToolchainErrorReason::BrokenInstallation, "executable path is empty");
    }
    std::error_code ec;
    const std::filesystem::path k_CanonExec = std::filesystem::canonical(executablePath, ec);
    if (ec || k_CanonExec.empty() || !k_CanonExec.is_absolute())
    {
        return MakeLayoutError(ToolchainErrorReason::BrokenInstallation,
                               "cannot resolve canonical executable path: '" + Utf8PathToString(executablePath) + "'",
                               Utf8PathToString(executablePath));
    }
    const std::filesystem::path k_Parent = k_CanonExec.parent_path();
    const std::filesystem::path k_Root = (k_Parent.filename() == "bin") ? k_Parent.parent_path() : k_Parent;
    if (k_Root.empty())
    {
        return MakeLayoutError(ToolchainErrorReason::BrokenInstallation,
                               "cannot derive installation root from executable path: '" +
                                   Utf8PathToString(k_CanonExec) + "'",
                               Utf8PathToString(k_CanonExec));
    }
    return std::pair{k_CanonExec, k_Root};
}

auto DetectHostLayout(const std::filesystem::path& executablePath, bool buildFlavorPortable,
                      const std::filesystem::path& devBuildDir, const EnvMap* envOverride)
    -> std::expected<HostLayout, ToolchainError>
{
    auto resolved = ResolveCanonicalRoot(executablePath);
    if (!resolved)
    {
        return std::unexpected(resolved.error());
    }

    HostLayout layout;
    layout.m_BuildFlavorPortable = buildFlavorPortable;
    layout.m_ExecutablePath = std::move(resolved->first);
    layout.m_Root = std::move(resolved->second);
    layout.m_DevBuildDir = devBuildDir;
    layout.m_ManifestPath = layout.m_Root / "toolchain.json";
    layout.m_StdlibRoot = layout.m_Root / "share" / "agni" / "stdlib" / "std";
    layout.m_TargetsRoot = layout.m_Root / "share" / "agni" / "targets";

    if (const auto k_Home = LookupEnv(envOverride, "AGNI_HOME"); k_Home && !k_Home->empty())
    {
        layout.m_HomeDir = StringToUtf8Path(*k_Home);
    }
    else if (const auto k_PosixHome = LookupEnv(envOverride, "HOME"); k_PosixHome && !k_PosixHome->empty())
    {
        layout.m_HomeDir = StringToUtf8Path(*k_PosixHome) / ".agni";
    }
    else if (const auto k_WinHome = LookupEnv(envOverride, "USERPROFILE"); k_WinHome && !k_WinHome->empty())
    {
        layout.m_HomeDir = StringToUtf8Path(*k_WinHome) / ".agni";
    }

    std::error_code ec;
    const bool k_HasManifest = std::filesystem::is_regular_file(layout.m_ManifestPath, ec) && !ec;

    const auto k_ModeEnv = LookupEnv(envOverride, "AGNI_TOOLCHAIN_MODE");
    if (k_ModeEnv.has_value())
    {
        auto parsedMode = ParseToolchainMode(*k_ModeEnv);
        if (!parsedMode)
        {
            return std::unexpected(parsedMode.error());
        }
        layout.m_Mode = *parsedMode;
        layout.m_ExplicitModeOverride = true;
        layout.m_ModeSource = "AGNI_TOOLCHAIN_MODE";
    }
    else if (buildFlavorPortable)
    {
        layout.m_Mode = ToolchainMode::Bundled;
        layout.m_ModeSource = "portable-flavor";
    }
    else if (k_HasManifest)
    {
        layout.m_Mode = ToolchainMode::Bundled;
        layout.m_ModeSource = "root-manifest";
    }
    else if (!devBuildDir.empty())
    {
        layout.m_Mode = ToolchainMode::Development;
        layout.m_ModeSource = "development-build";
    }
    else
    {
        layout.m_Mode = ToolchainMode::System;
        layout.m_ModeSource = "default-system";
    }

    if (layout.m_Mode == ToolchainMode::Bundled)
    {
        if (!k_HasManifest)
        {
            return MakeLayoutError(ToolchainErrorReason::BrokenInstallation,
                                   "broken portable installation: missing toolchain.json at '" +
                                       Utf8PathToString(layout.m_ManifestPath) +
                                       "' (refusing silent downgrade to system mode)",
                                   Utf8PathToString(layout.m_ManifestPath));
        }
        const auto k_Read = ReadBoundedConfined(layout.m_ManifestPath, k_MaxManifestBytes, layout.m_Root);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            return MakeLayoutError(ToolchainErrorReason::BrokenInstallation,
                                   "broken installation: cannot read toolchain.json at '" +
                                       Utf8PathToString(layout.m_ManifestPath) + "'",
                                   Utf8PathToString(layout.m_ManifestPath));
        }
        auto manifest = ParseHostManifest(k_Read.m_Text);
        if (!manifest)
        {
            return std::unexpected(manifest.error());
        }
        layout.m_ManifestSha256 = ComputeSha256Hex(k_Read.m_Text);
        layout.m_DefaultResourceDir = layout.m_Root / StringToUtf8Path(manifest->m_Llvm.m_ResourceDir);
        layout.m_Manifest = std::move(*manifest);
    }
    else if (layout.m_Mode == ToolchainMode::Development && buildFlavorPortable && devBuildDir.empty())
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidMode,
                               "AGNI_TOOLCHAIN_MODE=development is not available in portable flavor without a "
                               "development build directory",
                               "AGNI_TOOLCHAIN_MODE");
    }

    return layout;
}

auto ResolveExplicitOverride(ToolRole role, std::string_view envVar, std::string_view rawValue)
    -> std::expected<ResolvedTool, ToolchainError>
{
    const std::string_view k_RoleName = ToolRoleName(role);
    if (rawValue.empty())
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               std::string(envVar) + " is set but empty for tool role '" + std::string(k_RoleName) +
                                   "'",
                               envVar, k_RoleName);
    }
    const std::filesystem::path k_RawPath = StringToUtf8Path(rawValue);
    if (!k_RawPath.is_absolute())
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               std::string(envVar) + " must be an absolute path, got '" + std::string(rawValue) +
                                   "' (refusing silent fallback)",
                               envVar, k_RoleName, rawValue);
    }
    const auto k_Canon = CanonicalizePreservingLeaf(k_RawPath);
    if (!k_Canon)
    {
        return MakeLayoutError(ToolchainErrorReason::InvalidOverride,
                               std::string(envVar) + " points to missing or non-regular file '" +
                                   std::string(rawValue) + "' for role '" + std::string(k_RoleName) +
                                   "' (refusing silent fallback)",
                               envVar, k_RoleName, rawValue);
    }
    ResolvedTool tool;
    tool.m_Role = role;
    tool.m_Path = *k_Canon;
    tool.m_Provenance = ToolProvenance::Custom;
    tool.m_EnvSource = std::string(envVar);
    PopulateToolMetadata(tool);
    return tool;
}

auto ResolveHostTool(const HostLayout& layout, ToolRole role, const EnvMap& env,
                     const std::filesystem::path& devPath) -> std::expected<ResolvedTool, ToolchainError>
{
    const std::string_view k_EnvVar = ToolRoleEnvVar(role);
    const std::string_view k_RoleName = ToolRoleName(role);

    if (!k_EnvVar.empty())
    {
        const auto k_It = env.find(k_EnvVar);
        if (k_It != env.end())
        {
            return ResolveExplicitOverride(role, k_EnvVar, k_It->second);
        }
    }

    switch (layout.m_Mode)
    {
    case ToolchainMode::Bundled:
    {
        if (!layout.m_Manifest)
        {
            return MakeLayoutError(ToolchainErrorReason::BrokenInstallation,
                                   "bundled toolchain layout is missing loaded manifest for role '" +
                                       std::string(k_RoleName) + "'",
                                   "toolchain.json", k_RoleName);
        }
        const std::string_view k_Rel = ManifestToolRelPath(*layout.m_Manifest, role);
        if (k_Rel.empty())
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "bundled toolchain.json does not declare tool role '" + std::string(k_RoleName) +
                                       "' (set " + std::string(k_EnvVar) + " to an absolute path or repair toolchain)",
                                   "toolchain.json", k_RoleName);
        }
        const std::filesystem::path k_Candidate = layout.m_Root / StringToUtf8Path(k_Rel);
        if (const auto k_NoLinks = TryRequireNoLinks(layout.m_Root, StringToUtf8Path(k_Rel), "bundled tool");
            !k_NoLinks)
        {
            return MakeLayoutError(ToolchainErrorReason::PathInvalid,
                                   "bundled tool for role '" + std::string(k_RoleName) +
                                       "' uses forbidden link: " + k_NoLinks.error(),
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        std::error_code symEc;
        const auto k_SymStatus = std::filesystem::symlink_status(k_Candidate, symEc);
        if (symEc || !std::filesystem::exists(k_SymStatus))
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "bundled tool for role '" + std::string(k_RoleName) + "' missing at '" +
                                       std::string(k_Rel) + "'",
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        if (std::filesystem::is_symlink(k_SymStatus) || !std::filesystem::is_regular_file(k_SymStatus))
        {
            return MakeLayoutError(ToolchainErrorReason::PathInvalid,
                                   "bundled tool for role '" + std::string(k_RoleName) +
                                       "' is not a regular file (symlink forbidden): '" + std::string(k_Rel) + "'",
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        const auto k_TargetCanon = std::filesystem::canonical(k_Candidate, symEc);
        if (symEc || !IsPathInsideRoot(k_TargetCanon, layout.m_Root))
        {
            return MakeLayoutError(ToolchainErrorReason::PathInvalid,
                                   "bundled tool for role '" + std::string(k_RoleName) +
                                       "' escapes toolchain root: '" + Utf8PathToString(k_TargetCanon) + "'",
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        const auto k_Canon = CanonicalizePreservingLeaf(k_Candidate);
        if (!k_Canon)
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "bundled tool for role '" + std::string(k_RoleName) + "' missing at '" +
                                       std::string(k_Rel) + "'",
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        if (!IsPathInsideRoot(*k_Canon, layout.m_Root))
        {
            return MakeLayoutError(ToolchainErrorReason::PathInvalid,
                                   "bundled tool for role '" + std::string(k_RoleName) +
                                       "' escapes toolchain root: '" + Utf8PathToString(*k_Canon) + "'",
                                   "toolchain.json", k_RoleName, k_Rel);
        }
        ResolvedTool tool;
        tool.m_Role = role;
        tool.m_Path = *k_Canon;
        tool.m_Provenance = ToolProvenance::Bundled;
        tool.m_EnvSource = "toolchain.json";
        PopulateToolMetadata(tool);
        return tool;
    }
    case ToolchainMode::Development:
    {
        if (devPath.empty())
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "development tool path not configured for role '" + std::string(k_RoleName) +
                                       "' (set " + std::string(k_EnvVar) + " to an absolute path)",
                                   "development", k_RoleName);
        }
        const auto k_Canon = CanonicalizePreservingLeaf(devPath);
        if (!k_Canon)
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "development tool for role '" + std::string(k_RoleName) + "' missing at '" +
                                       Utf8PathToString(devPath) + "'",
                                   "development", k_RoleName, Utf8PathToString(devPath));
        }
        ResolvedTool tool;
        tool.m_Role = role;
        tool.m_Path = *k_Canon;
        tool.m_Provenance = ToolProvenance::Development;
        tool.m_EnvSource = "development";
        PopulateToolMetadata(tool);
        return tool;
    }
    case ToolchainMode::System:
    {
        const std::filesystem::path k_Found = ProbeSystemTool(role, env);
        if (k_Found.empty())
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "system tool not found for role '" + std::string(k_RoleName) + "' (set " +
                                       std::string(k_EnvVar) + " to an absolute path)",
                                   "system", k_RoleName);
        }
        ResolvedTool tool;
        tool.m_Role = role;
        tool.m_Path = k_Found;
        tool.m_Provenance = ToolProvenance::System;
        tool.m_EnvSource = "system";
        PopulateToolMetadata(tool);
        return tool;
    }
    }
    std::abort();
}

auto ResolveResourceDir(const HostLayout& layout, const ResolvedTool& clangTool,
                        const std::filesystem::path& devResourceDir, const ResolvedTool& libclangTool)
    -> std::expected<std::pair<std::filesystem::path, ToolProvenance>, ToolchainError>
{
    std::error_code ec;
    const bool k_HasCustomOverride = (clangTool.m_Provenance == ToolProvenance::Custom) ||
                                     (libclangTool.m_Provenance == ToolProvenance::Custom);
    if (layout.m_Mode == ToolchainMode::Bundled && !k_HasCustomOverride)
    {
        if (layout.m_DefaultResourceDir.empty() || !std::filesystem::is_directory(layout.m_DefaultResourceDir, ec) ||
            ec)
        {
            return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                                   "bundled Clang resource directory missing at '" +
                                       Utf8PathToString(layout.m_DefaultResourceDir) + "'",
                                   "toolchain.json", "resource-dir");
        }
        const std::filesystem::path k_Canon = std::filesystem::canonical(layout.m_DefaultResourceDir, ec);
        if (ec || !IsPathInsideRoot(k_Canon, layout.m_Root))
        {
            return MakeLayoutError(ToolchainErrorReason::PathInvalid,
                                   "bundled Clang resource directory escapes toolchain root", "toolchain.json",
                                   "resource-dir");
        }
        return std::pair{k_Canon, ToolProvenance::Bundled};
    }

    if (layout.m_Mode == ToolchainMode::Development && !k_HasCustomOverride && !devResourceDir.empty())
    {
        if (std::filesystem::is_directory(devResourceDir, ec) && !ec)
        {
            const std::filesystem::path k_Canon = std::filesystem::canonical(devResourceDir, ec);
            if (!ec)
            {
                return std::pair{k_Canon, ToolProvenance::Development};
            }
        }
    }

    const auto k_ProbeNearTool = [](const ResolvedTool& tool)
        -> std::optional<std::pair<std::filesystem::path, ToolProvenance>>
    {
        if (tool.Empty())
        {
            return std::nullopt;
        }
        std::error_code localEc;
        const std::filesystem::path k_Prefix = tool.m_Path.parent_path().parent_path() / "lib" / "clang";
        if (!std::filesystem::is_directory(k_Prefix, localEc) || localEc)
        {
            return std::nullopt;
        }
        std::filesystem::path best;
        uint64_t bestMajor = 0;
        bool found = false;
        for (const auto& k_Entry : std::filesystem::directory_iterator(k_Prefix, localEc))
        {
            if (localEc)
            {
                return std::nullopt;
            }
            std::error_code dirEc;
            if (!k_Entry.is_directory(dirEc) || dirEc)
            {
                continue;
            }
            const std::string k_Name = Utf8PathToString(k_Entry.path().filename());
            uint64_t major = 0;
            const auto [k_Ptr, k_ParseEc] =
                std::from_chars(k_Name.data(), k_Name.data() + k_Name.size(), major);
            if (k_ParseEc != std::errc{} || k_Ptr != k_Name.data() + k_Name.size())
            {
                continue;
            }
            if (!found || major > bestMajor)
            {
                found = true;
                bestMajor = major;
                best = k_Entry.path();
            }
        }
        if (!found)
        {
            return std::nullopt;
        }
        const std::filesystem::path k_Canon = std::filesystem::canonical(best, localEc);
        if (localEc || k_Canon.empty())
        {
            return std::nullopt;
        }
        return std::pair{k_Canon, tool.m_Provenance};
    };

    if (libclangTool.m_Provenance == ToolProvenance::Custom && clangTool.m_Provenance != ToolProvenance::Custom)
    {
        if (auto found = k_ProbeNearTool(libclangTool))
        {
            return *found;
        }
        if (auto found = k_ProbeNearTool(clangTool))
        {
            return *found;
        }
    }
    else
    {
        if (auto found = k_ProbeNearTool(clangTool))
        {
            return *found;
        }
        if (auto found = k_ProbeNearTool(libclangTool))
        {
            return *found;
        }
    }

    return MakeLayoutError(ToolchainErrorReason::ToolMissing,
                           "Clang resource directory not found for provider '" +
                               std::string(ToolchainModeName(layout.m_Mode)) + "'",
                           ToolchainModeName(layout.m_Mode), "resource-dir");
}

} // namespace Agni::Toolchain
