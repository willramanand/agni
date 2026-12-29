#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::BindC
{

struct ValidatedHeaderSpec
{
    std::string m_InnerPath;
    bool m_IsAngledSystem = false;
};

struct ResolvedPkgConfig
{
    std::vector<std::string> m_IncludeDirs;
    std::vector<std::string> m_SystemIncludes;
    std::vector<std::string> m_Defines;
    std::vector<std::string> m_Libs;
    std::vector<std::string> m_LibraryDirs;
};

// Validates an import C header specifier ("foo/bar.h" or "<vulkan/vulkan.h>").
// Rejects leading '/', '\\', drive letters, UNC paths, NUL/control chars, and
// '.' / '..' segments.
auto ValidateHeaderSpec(std::string_view rawSpec, std::string& error) -> std::optional<ValidatedHeaderSpec>;

// Canonicalizes `path` (weakly_canonical over absolute), returning empty on
// error.
auto CanonicalConfinedPath(const std::filesystem::path& path) -> std::filesystem::path;

// Returns true iff `candidate` equals or lies strictly underneath canonical
// `root`.
auto PathWithinRoot(const std::filesystem::path& candidate, const std::filesystem::path& root) -> bool;

// Confines a path against at least one canonical root in `allowed_roots`.
auto PathWithinAnyRoot(const std::filesystem::path& candidate, const std::vector<std::filesystem::path>& allowedRoots)
    -> bool;

// Expands and confines a package-relative or `${ENV}/sub` entry.
// When `is_root_package == false`, `${ENV}` interpolation is rejected
// (dependencies stay strictly package-confined).
auto ResolveInteropPath(const std::filesystem::path& packageRoot, std::string_view entry, bool isRootPackage,
                        std::string& error, std::filesystem::path* outEnvRoot = nullptr)
    -> std::optional<std::filesystem::path>;

// Validates a library stem (`[c-interop].libs` or `-l<stem>`). Rejects empty,
// '-', ':', '/', '\\'.
auto ValidLinkLibName(std::string_view name) -> bool;

// Spawns `pkg-config` directly (argv-only, no shell) with `--` separator,
// allowlisting only
// `-I`, `-isystem`, `-D`, `-l`, and `-L` flags. Refuses specs when
// `is_root_package == false`.
auto ResolvePkgConfig(const std::vector<std::string>& specs, bool isRootPackage, std::string_view pkgConfigBin,
                      unsigned timeoutMs, std::string& error) -> std::optional<ResolvedPkgConfig>;

// Parses raw `pkg-config --cflags --libs` output directly (exposed for unit
// testing & reuse).
auto ParsePkgConfigFlags(std::string_view stdoutText, std::string& error) -> std::optional<ResolvedPkgConfig>;

} // namespace Agni::BindC
