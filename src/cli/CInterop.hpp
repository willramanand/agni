#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "Target.hpp"

namespace Agni
{
struct TargetDescription;
} // namespace Agni

namespace Agni::Cli
{
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropPrepared
{
    std::vector<Project::CImport> m_EntryCImports;
    std::map<std::string, std::vector<Project::CImport>> m_PerPkgCImports;
    std::vector<std::string> m_LinkLibraries;
    std::vector<std::filesystem::path> m_LinkLibraryDirs;
    std::vector<std::filesystem::path> m_LinkArchives;
    std::vector<Project::CImportLock> m_LockRows;
    std::set<std::string> m_LockNames;
};

// Binding discovery reads a resolved graph. The caller owns the graph and
// attaches generated packages only after the lock checks succeed.
struct CInteropRequest
{
    const Project::Graph& m_Graph;
    const TargetDescription& m_Target;
    const Project::FeatureSets& m_FeatureSets;
    const std::vector<std::string>& m_ProfileChain;
    const std::filesystem::path& m_Root;
    const std::filesystem::path& m_ExeDir;
    const std::vector<std::filesystem::path>& m_TestFiles;
    bool m_AllowGenerate;
    bool m_Locked;
    bool m_Vendor;
    bool m_TestCommand;
    std::filesystem::path m_Sysroot{};

    [[nodiscard]]
    auto Prepare() const -> std::expected<CInteropPrepared, Project::Error>;
};
} // namespace Agni::Cli
