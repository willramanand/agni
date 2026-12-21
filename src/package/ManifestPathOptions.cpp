#include "package/ManifestPathOptions.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Diagnostic.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;

auto ResolveRelativeManifestPath(const Fs::path& root, const std::string& relative, const std::string& where,
                                 bool requireExists, bool directory, const std::string& absHint)
    -> std::expected<Fs::path, Error>
{
    const Fs::path k_Given(relative);
    const bool k_HasRoot = k_Given.is_absolute() || k_Given.has_root_name() || k_Given.has_root_directory();
    if (!relative.empty() && k_HasRoot && !absHint.empty())
    {
        return PackageError("PKG0001", absHint);
    }
    const bool k_Parent = std::any_of(k_Given.begin(), k_Given.end(),
                                      [](const Fs::path& part)
                                      {
                                          return part == "..";
                                      });
    if (relative.empty() || k_HasRoot || k_Parent)
    {
        return PackageError("PKG0001", where + " paths must be relative to the package root, without '..'");
    }
    std::error_code error;
    const auto k_Path = Fs::weakly_canonical(root / k_Given, error);
    const auto k_Inside = k_Path.lexically_relative(root);
    if (error || k_Inside.empty() || *k_Inside.begin() == ".." || k_Inside.is_absolute())
    {
        return PackageError("PKG0001", where + " path resolves outside the package root");
    }
    if (requireExists && (directory ? !Fs::is_directory(k_Path, error) : !Fs::is_regular_file(k_Path, error)))
    {
        return PackageError("PKG0002", where + (directory ? " include is not a directory inside the package"
                                                          : " header is not a file inside the package"));
    }
    return k_Path;
}

// Slice 3 (D793): an include root `${NAME}` or `${NAME}/rel/dir` outside the
// package. Trust rule: the root manifest (D-C288) may name only directories the
// user's environment points at (an SDK variable such as VULKAN_SDK), never a
// literal absolute path; NAME is a C identifier, its value an absolute path,
// `rel` has no `..` / root, and the canonical result (links resolved) stays
// under the canonical value. Values are never echoed.
auto ResolveEnvManifestPath(const std::string& text, const std::string& where, Fs::path& baseOut, bool requireExists)
    -> std::expected<Fs::path, Error>
{
    const auto k_Close = text.find('}');
    const auto k_Name = k_Close == std::string::npos ? std::string{} : text.substr(2, k_Close - 2);
    const bool k_Identifier =
        !k_Name.empty() && k_Name.size() <= 64 && (k_Name[0] < '0' || k_Name[0] > '9') &&
        std::all_of(k_Name.begin(), k_Name.end(),
                    [](char c)
                    {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
                    });
    const auto k_Rest = k_Close == std::string::npos ? std::string{} : text.substr(k_Close + 1);
    if (!k_Identifier || (!k_Rest.empty() && k_Rest[0] != '/'))
    {
        return PackageError("PKG0001", where + " environment roots are ${NAME} or ${NAME}/relative/dir with an "
                                               "ASCII C identifier NAME");
    }
    const Fs::path k_Relative(k_Rest.empty() ? std::string{} : k_Rest.substr(1));
    if (k_Relative.has_root_name() || k_Relative.has_root_directory() ||
        std::any_of(k_Relative.begin(), k_Relative.end(),
                    [](const Fs::path& part)
                    {
                        return part == "..";
                    }))
    {
        return PackageError("PKG0001", where + " ${" + k_Name +
                                           "} sub-path must be relative, without "
                                           "'..'");
    }
    const auto k_Value = Agni::TryEnvironmentValue(k_Name.c_str());
    if (!k_Value)
    {
        return PackageError("PKG0002", where + " " + k_Value.error());
    }
    if (!*k_Value || (*k_Value)->empty())
    {
        return PackageError("PKG0002", where + " environment variable " + k_Name + " is not set");
    }
    std::error_code error;
    const Fs::path k_BaseGiven(**k_Value);
    if (!k_BaseGiven.is_absolute())
    {
        return PackageError("PKG0001", where + " environment variable " + k_Name + " must hold an absolute path");
    }
    const auto k_Base = Fs::weakly_canonical(k_BaseGiven, error);
    const auto k_Path =
        error ? Fs::path{} : (k_Relative.empty() ? k_Base : Fs::weakly_canonical(k_Base / k_Relative, error));
    // An empty relative result = no lexical path (another drive / UNC root):
    // outside too.
    const auto k_Inside = k_Path.lexically_relative(k_Base);
    if (error || k_Path.empty() || k_Inside.empty() || *k_Inside.begin() == ".." || k_Inside.is_absolute())
    {
        return PackageError("PKG0001", where + " ${" + k_Name + "} sub-path resolves outside " + k_Name);
    }
    if (requireExists && !Fs::is_directory(k_Path, error))
    {
        return PackageError("PKG0002", where + " ${" + k_Name + "} include is not a directory");
    }
    baseOut = k_Base;
    return k_Path;
}

} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{
namespace
{

auto ResolveBuildPath(const Fs::path& root, const std::string& raw, const std::string& where,
                      std::vector<Fs::path>& envBases) -> std::expected<Fs::path, Error>
{
    if (!raw.starts_with("${"))
    {
        return ResolveRelativeManifestPath(root, raw, where, false, true,
                                           where + " in " + "agni.toml" +
                                               " must be a relative path or ${ENV_VAR}/...; use --build-dir / "
                                               "--copy-to or AGNI_BUILD_DIR for absolute paths");
    }
    Fs::path base;
    auto path = ResolveEnvManifestPath(raw, where, base, false);
    if (!path)
    {
        return path;
    }
    if (std::find(envBases.begin(), envBases.end(), base) == envBases.end())
    {
        envBases.push_back(std::move(base));
    }
    return path;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto ParseBuildTable(const toml::table& data, const Fs::path& canonicalRoot, Package& package)
    -> std::expected<void, Error>
{
    if (!data.contains("build"))
    {
        return {};
    }
    const auto* build = data["build"].as_table();
    if (!build)
    {
        return PackageError("PKG0001", "[build] must be a table");
    }
    for (const auto& [field, value] : *build)
    {
        if (field.str() != "dir" && field.str() != "copy_to")
        {
            return PackageError("PKG0001", "[build] supports only the dir and copy_to keys");
        }
        const std::string k_Where = "[build] " + std::string(field.str());
        const auto* text = value.as_string();
        if (!text || text->get().empty() || text->get().size() > 4096)
        {
            return PackageError("PKG0001", k_Where + " must be a non-empty string (at most 4096 "
                                                     "bytes)");
        }
        const std::string& raw = text->get();
        auto resolved = ResolveBuildPath(canonicalRoot, raw, k_Where, package.m_BuildEnvBases);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        if (field.str() == "dir")
        {
            package.m_BuildDir = raw;
            package.m_BuildDirPath = std::move(*resolved);
        }
        else
        {
            package.m_CopyTo = raw;
            package.m_CopyToPath = std::move(*resolved);
        }
    }
    return {};
}

} // namespace Agni::Project::Internal
