#include "cli/TestInputs.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;

auto TryCollectTestPrograms(const Fs::path& root) -> std::expected<std::vector<Fs::path>, Project::Error>
{
    std::vector<Fs::path> found;
    const auto k_Directory = root / "tests";
    std::error_code ec;
    const Fs::file_status k_SymStatus = Fs::symlink_status(k_Directory, ec);
    if (ec)
    {
        if (ec == std::errc::no_such_file_or_directory)
        {
            return found;
        }
        return std::unexpected(Project::Error("PKG0010", "cannot inspect tests directory: " + ec.message()));
    }
    if (k_SymStatus.type() == Fs::file_type::not_found)
    {
        return found;
    }
    const Fs::file_status k_DirStatus = Fs::status(k_Directory, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0010", "cannot access tests directory: " + ec.message()));
    }
    if (!Fs::is_directory(k_DirStatus))
    {
        return std::unexpected(Project::Error("PKG0010", "tests path is not a directory: " + k_Directory.string()));
    }
    Fs::directory_iterator it(k_Directory, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0010", "cannot enumerate tests directory: " + ec.message()));
    }
    const Fs::directory_iterator k_End;
    while (it != k_End)
    {
        std::error_code entryEc;
        const bool k_IsFile = it->is_regular_file(entryEc);
        if (entryEc)
        {
            return std::unexpected(Project::Error("PKG0010", "cannot inspect test entry '" + it->path().string() +
                                                                 "': " + entryEc.message()));
        }
        if (k_IsFile && it->path().extension() == ".agni")
        {
            found.push_back(it->path());
        }
        it.increment(ec);
        if (ec)
        {
            return std::unexpected(
                Project::Error("PKG0010", "error while enumerating tests directory: " + ec.message()));
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

auto CollectTestPrograms(const Fs::path& root) -> std::vector<Fs::path>
{
    auto res = TryCollectTestPrograms(root);
    return res ? std::move(*res) : std::vector<Fs::path>{};
}

TestPackage::TestPackage(const Project::Graph& base) : m_Base(base), m_Alias(base.m_Packages.at(base.m_Entry).m_Name)
{
    // Hyphens map to underscores. Names which still aren't identifiers
    // (such as keywords) do not gain an alias.
    std::replace(m_Alias.begin(), m_Alias.end(), '-', '_');
    m_ValidAlias = Project::ValidAlias(m_Alias);
    m_ShadowedByDependency = m_ValidAlias && base.m_Packages.at(base.m_Entry).m_Dependencies.contains(m_Alias);
}

void TestPackage::AddFeatures(Project::FeatureSets& features) const
{
    const auto& id = m_Base.m_Packages.at(m_Base.m_Entry).m_Id;
    if (const auto k_Found = features.find(id); k_Found != features.end())
    {
        features[id + "_tests"] = k_Found->second;
    }
}

auto TestPackage::GraphFor(const Fs::path& entry, const Fs::path& bundleDirectory) const -> Project::Graph
{
    Project::Graph graph = m_Base;
    const auto& own = graph.m_Packages.at(graph.m_Entry);
    Project::Package program = own;
    program.m_Id = own.m_Id + "_tests";
    program.m_Name = own.m_Name + "-tests";
    if (!bundleDirectory.empty())
    {
        program.m_Root = bundleDirectory;
        program.m_SourceRoot = bundleDirectory;
    }
    program.m_Entry = entry;
    if (m_ValidAlias && !own.m_Dependencies.contains(m_Alias))
    {
        program.m_Dependencies.emplace(m_Alias, own.m_Id);
    }
    graph.m_Entry = program.m_Id;
    graph.m_Packages.emplace(program.m_Id, std::move(program));
    return graph;
}
} // namespace Agni::Cli
