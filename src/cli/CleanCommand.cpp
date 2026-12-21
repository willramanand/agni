#include "cli/CleanCommand.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "cli/CompilerInputs.hpp"
#include "cli/ProjectReport.hpp"
#include "DiagnosticRender.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;
namespace
{
auto FormatBytes(std::uintmax_t bytes) -> std::string
{
    if (bytes < 1024)
    {
        return std::to_string(bytes) + " B";
    }
    if (bytes < std::uintmax_t{1024} * 1024)
    {
        const auto k_Tenths = (bytes * 10) / 1024;
        return std::to_string(k_Tenths / 10) + "." + std::to_string(k_Tenths % 10) + " KiB";
    }
    const auto k_Tenths = (bytes * 10) / (std::uintmax_t{1024} * 1024);
    return std::to_string(k_Tenths / 10) + "." + std::to_string(k_Tenths % 10) + " MiB";
}
} // namespace

auto RunCleanCommand(const Fs::path& manifest, const std::string& cliBuildDir, const ProjectReport& report)
    -> std::expected<int, Project::Error>
{
    const auto k_RootRes = Project::TryDiscover(manifest);
    if (!k_RootRes)
    {
        return std::unexpected(k_RootRes.error());
    }
    const Fs::path& root = *k_RootRes;
    std::size_t removedFiles = 0;
    std::size_t removedDirs = 0;
    std::uintmax_t removedBytes = 0;
    const auto k_RemoveDirTree = [&](const Fs::path& full) -> std::expected<void, Project::Error>
    {
        std::error_code ec;
        for (Fs::recursive_directory_iterator it(full, Fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            std::error_code fEc;
            if (it->is_regular_file(fEc) && !fEc)
            {
                ++removedFiles;
                const auto k_Sz = Fs::file_size(it->path(), fEc);
                if (!fEc)
                {
                    removedBytes += k_Sz;
                }
            }
        }
        std::error_code rmEc;
        Fs::remove_all(full, rmEc);
        if (rmEc)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot remove " + full.string() + ": " + rmEc.message()));
        }
        ++removedDirs;
        return {};
    };
    const auto k_CleanDir = [&](const Fs::path& rel) -> std::expected<void, Project::Error>
    {
        std::error_code ec;
        const auto k_Full = root / rel;
        const auto k_Status = Fs::symlink_status(k_Full, ec);
        if (ec || k_Status.type() == Fs::file_type::not_found)
        {
            return {};
        }
        if (rel.has_parent_path())
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(root, rel.parent_path(), "clean artifact parent"); !k_Ok)
            {
                return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
            }
        }
        if (k_Status.type() != Fs::file_type::directory)
        {
            return {};
        }
        return k_RemoveDirTree(k_Full);
    };
    const auto k_EnvBuild = Agni::TryAgniEnv("BUILD_DIR");
    const bool k_CliOrEnvBuild = !cliBuildDir.empty() || (k_EnvBuild && *k_EnvBuild && !(*k_EnvBuild)->empty());
    const auto k_StateDir = std::string(".agni");
    std::optional<Fs::path> configuredBuildDir;
    if (!k_CliOrEnvBuild)
    {
        auto cfgRes = Project::TryConfiguredBuildDir(root);
        if (!cfgRes)
        {
            return std::unexpected(cfgRes.error());
        }
        configuredBuildDir = std::move(*cfgRes);
    }
    const auto k_EffectiveBuildRoot = ResolveBuildRoot(root, cliBuildDir, configuredBuildDir);
    if (const auto k_Ok = k_CleanDir(".agni"); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (const auto k_Ok = k_CleanDir(Fs::path("target") / "fuzz"); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (const auto k_Ok = k_CleanDir(Fs::path("build") / "doc"); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (!Agni::SamePath(k_EffectiveBuildRoot, root / k_StateDir / "build") &&
        !Agni::SamePath(k_EffectiveBuildRoot, root / k_StateDir) &&
        !Agni::SamePath(k_EffectiveBuildRoot, root / ".agni/build") &&
        !Agni::SamePath(k_EffectiveBuildRoot, root / ".crux/build"))
    {
        std::error_code ec;
        const auto k_Status = Fs::symlink_status(k_EffectiveBuildRoot, ec);
        if (!ec && k_Status.type() != Fs::file_type::not_found)
        {
            if (k_Status.type() == Fs::file_type::symlink)
            {
                return std::unexpected(Project::Error("PKG0003", "refusing to clean symlink build directory: " +
                                                                     k_EffectiveBuildRoot.string()));
            }
            if (k_Status.type() == Fs::file_type::directory)
            {
                std::error_code canonEc;
                const auto k_CanonTarget = Fs::weakly_canonical(k_EffectiveBuildRoot, canonEc);
                const auto k_RelToTarget = root.lexically_relative(k_CanonTarget);
                const bool k_IsAncestorOfRoot =
                    !k_RelToTarget.empty() && !k_RelToTarget.is_absolute() && *k_RelToTarget.begin() != "..";
                if (canonEc || k_CanonTarget.empty() || Agni::SamePath(k_CanonTarget, root) ||
                    Agni::SamePath(k_CanonTarget, k_CanonTarget.root_path()) ||
                    Agni::SamePath(k_CanonTarget, root.root_path()) || k_IsAncestorOfRoot)
                {
                    return std::unexpected(Project::Error("PKG0003", "refusing to clean unsafe build directory: " +
                                                                         k_EffectiveBuildRoot.string()));
                }
                const auto k_Inside = k_EffectiveBuildRoot.lexically_relative(root);
                if (!k_Inside.empty() && !k_Inside.is_absolute() && *k_Inside.begin() != "..")
                {
                    if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_Inside, "clean build directory"); !k_Ok)
                    {
                        return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
                    }
                }
                if (const auto k_Ok = k_RemoveDirTree(k_EffectiveBuildRoot); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
            }
        }
    }
    for (const auto* parent : {"target", "build"})
    {
        std::error_code ec;
        const auto k_P = root / parent;
        if (Fs::symlink_status(k_P, ec).type() == Fs::file_type::directory && Fs::is_empty(k_P, ec) && !ec)
        {
            Fs::remove(k_P, ec);
        }
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
        if (removedFiles > 0 || removedDirs > 0)
        {
            std::cerr << k_P.m_GreenBold << "Cleaned" << k_P.m_Reset << ' ' << removedFiles << " file(s) ("
                      << FormatBytes(removedBytes) << ")\n";
        }
        else
        {
            std::cerr << "Nothing to clean\n";
        }
    }
    report.Emit(0);
    return 0;
}

} // namespace Agni::Cli
