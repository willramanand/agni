#include "package/Paths.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <system_error>

#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "support/ToolName.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

// Whether any entry occupies `path`. Unlike Fs::exists this does not follow
// symlinks, so a dangling one counts. A status that cannot be read (say, a
// directory without search permission) is an error, never an answer: either
// answer would let a source walk skip a package boundary.
auto PathOccupied(const Fs::path& path) -> std::expected<bool, Error>
{
    std::error_code error;
    const auto k_Status = Fs::symlink_status(path, error);
    if (k_Status.type() == Fs::file_type::not_found)
    {
        return false;
    }
    if (error)
    {
        return PackageError("PKG0003", "cannot inspect " + path.string() + "; check its permissions");
    }
    return true;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto ManifestIn(const Fs::path& directory) -> std::optional<Fs::path>
{
    auto path = directory / "agni.toml";
    std::error_code ec;
    if (Fs::is_regular_file(path, ec))
    {
        return path;
    }
    return std::nullopt;
}

// A directory holding a manifest entry, a dangling symlink included, is its own
// package.
auto HasManifest(const Fs::path& directory) -> std::expected<bool, Error>
{
    return PathOccupied(directory / "agni.toml");
}

auto RequiredManifestIn(const Fs::path& directory) -> Fs::path
{
    if (auto found = ManifestIn(directory))
    {
        return *found;
    }
    return directory / "agni.toml";
}

auto PortablePath(const Fs::path& path, const Fs::path& root) -> std::string
{
    const auto k_Relative = path.lexically_relative(root);
    return k_Relative.empty() ? path.generic_string() : k_Relative.generic_string();
}

auto NormalizeLogical(const Fs::path& p) -> Fs::path
{
    std::error_code ec;
    const auto k_Abs = Fs::absolute(p, ec);
    auto norm = (ec ? p : k_Abs).lexically_normal();
    while (norm.has_relative_path())
    {
        const auto k_Last = norm.filename();
        if (!k_Last.empty() && k_Last != ".")
        {
            break;
        }
        const auto k_Parent = norm.parent_path();
        if (k_Parent == norm || k_Parent.empty())
        {
            break;
        }
        norm = k_Parent;
    }
    return norm;
}

auto ContainedPath(const Fs::path& root, const std::string& relative) -> std::expected<Fs::path, Error>
{
    if (Fs::path(relative).is_absolute())
    {
        return PackageError("PKG0001", "package source paths must be relative: " + relative);
    }
    // A name the OS cannot inspect (a segment over NAME_MAX, say) is refused,
    // never thrown.
    std::error_code error;
    auto path = Fs::weakly_canonical(root / relative, error);
    if (error)
    {
        return PackageError("PKG0001", "package source path cannot be resolved: " + relative);
    }
    auto at = path.begin();
    for (const auto& part : root)
    {
        if (at == path.end() || *at++ != part)
        {
            return PackageError("PKG0001", "package source escapes its declared root: " + relative);
        }
    }
    return path;
}

} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto FindManifestFile(const Fs::path& directory) -> std::optional<Fs::path>
{
    return Internal::ManifestIn(directory);
}

auto LockPath(const Fs::path& scopeRoot) -> Fs::path
{
    return scopeRoot / "agni.lock";
}

auto TryDiscover(const Fs::path& start, Fs::path* logicalOut) -> std::expected<Fs::path, Error>
{
    auto root = Internal::NormalizeLogical(start);
    std::error_code ec;
    if (!Fs::exists(root, ec) || ec)
    {
        return Internal::PackageError("PKG0002", "requested manifest/directory does not exist: " + root.string());
    }
    if (Fs::is_regular_file(root, ec) && !ec)
    {
        const auto k_Name = root.filename().string();
        if (k_Name != "agni.toml")
        {
            return Internal::PackageError("PKG0001", "--manifest-path must name agni.toml or its containing directory");
        }
        root = root.parent_path();
    }
    for (;;)
    {
        if (Internal::ManifestIn(root))
        {
            if (logicalOut)
            {
                *logicalOut = root;
            }
            auto canonical = Fs::canonical(root, ec);
            if (ec)
            {
                return Internal::PackageError("PKG0002", "cannot resolve directory: " + root.string());
            }
            return canonical;
        }
        const auto k_Legacy = Internal::PathOccupied(root / "crux.toml");
        if (!k_Legacy)
        {
            return std::unexpected(k_Legacy.error());
        }
        if (*k_Legacy)
        {
            return Internal::PackageError("PKG0002", "legacy project found. Convert it to agni.toml before using Agni");
        }
        if (root == root.parent_path())
        {
            return Internal::PackageError("PKG0002", "no agni.toml found; create a project with " +
                                                         std::string(k_ToolName) + " new NAME");
        }
        root = root.parent_path();
    }
}

} // namespace Agni::Project

namespace Agni::Project::Internal
{

// Tool and dependency trees a source walk never enters (hidden directories are
// skipped too).
auto UnownedDirectories() -> const std::set<std::string>&
{
    static const std::set<std::string> k_Names = {"third_party",   "vendor",      "build",
                                                  "build-release", "build-linux", "build-linux-release"};
    return k_Names;
}

} // namespace Agni::Project::Internal
