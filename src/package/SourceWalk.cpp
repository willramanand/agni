#include "package/SourceWalk.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "git_source.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Manifest.hpp"
#include "package/PackageGraph.hpp"
#include "package/Paths.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

// Regular .agni files under `directory`, in sorted order. Links are neither
// followed nor formatted (a rename would replace the link), and `package_root`,
// when given, keeps the walk inside that package: a nested directory with its
// own manifest is another package.
auto CollectSources(const Fs::path& directory, const Fs::path* packageRoot, std::set<Fs::path>& sources)
    -> std::expected<void, Error>
{
    std::error_code ec;
    if (!Fs::is_directory(directory, ec) || ec)
    {
        return {};
    }
    for (auto iterator = Fs::recursive_directory_iterator(directory, ec);
         !ec && iterator != Fs::recursive_directory_iterator(); iterator.increment(ec))
    {
        const auto& entry = *iterator;
        std::error_code statusEc;
        const auto k_Own = entry.symlink_status(statusEc).type();
        if (statusEc)
        {
            return PackageError("PKG0003", "cannot inspect " + entry.path().string() + "; check its permissions");
        }
        if (k_Own == Fs::file_type::directory)
        {
            const auto k_Name = entry.path().filename().string();
            bool hasManifest = false;
            if (packageRoot && entry.path() != *packageRoot)
            {
                const auto k_Has = HasManifest(entry.path());
                if (!k_Has)
                {
                    return std::unexpected(k_Has.error());
                }
                hasManifest = *k_Has;
            }
            if (k_Name.starts_with('.') || UnownedDirectories().contains(k_Name) || hasManifest)
            {
                iterator.disable_recursion_pending();
            }
            continue;
        }
        if (k_Own == Fs::file_type::regular && entry.path().extension() == ".agni")
        {
            sources.insert(entry.path().lexically_normal());
        }
    }
    if (ec)
    {
        return PackageError("PKG0003", "cannot scan " + directory.string() + ": " + ec.message());
    }
    return {};
}

auto TryPackageSources(const Fs::path& root) -> std::expected<std::vector<Fs::path>, Error>
{
    const auto k_Package = ReadPackage(GitFetch::unprepared, root, root, {}, {}, nullptr, nullptr, false);
    if (!k_Package)
    {
        return std::unexpected(k_Package.error());
    }
    std::set<Fs::path> sources;
    for (const auto& directory : {k_Package->m_SourceRoot, root / "tests", root / "examples"})
    {
        if (auto ok = CollectSources(directory, &root, sources); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    std::error_code ec;
    if (Fs::is_regular_file(k_Package->m_Entry, ec) && !ec && k_Package->m_Entry.extension() == ".agni")
    {
        sources.insert(k_Package->m_Entry.lexically_normal());
    }
    return std::vector<Fs::path>{sources.begin(), sources.end()};
}

auto TryModuleSources(const Package& package) -> std::expected<std::vector<Fs::path>, Error>
{
    std::set<Fs::path> sources;
    if (auto ok = CollectSources(package.m_SourceRoot, &package.m_Root, sources); !ok)
    {
        return std::unexpected(ok.error());
    }
    // A source root that is the package root also holds the tests and examples,
    // which are programs of their own, not modules of the package.
    std::error_code ec;
    if (Fs::is_directory(package.m_SourceRoot, ec) && !ec)
    {
        const bool k_Same = Fs::equivalent(package.m_SourceRoot, package.m_Root, ec);
        if (ec)
        {
            return PackageError("PKG0003",
                                "cannot compare " + package.m_SourceRoot.string() + " and " + package.m_Root.string());
        }
        if (k_Same)
        {
            for (const auto& name : {"tests", "examples"})
            {
                const auto k_Skipped = (package.m_Root / name).lexically_normal();
                std::erase_if(
                    sources,
                    [&](const Fs::path& file)
                    {
                        return std::mismatch(k_Skipped.begin(), k_Skipped.end(), file.begin(), file.end()).first ==
                               k_Skipped.end();
                    });
            }
        }
    }
    return std::vector<Fs::path>{sources.begin(), sources.end()};
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto TryModuleSources(const Package& package) -> std::expected<std::vector<Fs::path>, Error>
{
    return Internal::TryModuleSources(package);
}

auto TryDiscoverPackageSources(const Fs::path& start) -> std::expected<std::vector<Fs::path>, SourceWalkError>
{
    auto root = TryDiscover(start);
    if (!root)
    {
        return std::unexpected(SourceWalkError{!root.error().m_Code.empty(), root.error().what()});
    }
    auto sources = Internal::TryPackageSources(*root);
    if (!sources)
    {
        return std::unexpected(SourceWalkError{!sources.error().m_Code.empty(), sources.error().what()});
    }
    return std::move(*sources);
}

auto TryDirectorySources(const Fs::path& directory) -> std::expected<std::vector<Fs::path>, std::string>
{
    std::set<Fs::path> sources;
    auto ok = Internal::CollectSources(directory, nullptr, sources);
    if (!ok)
    {
        return std::unexpected(std::string(ok.error().what()));
    }
    return std::vector<Fs::path>{sources.begin(), sources.end()};
}

} // namespace Agni::Project
