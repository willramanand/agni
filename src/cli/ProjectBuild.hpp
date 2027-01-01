#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"
#include "package/PackageGraph.hpp"
#include "Target.hpp"

namespace Agni
{
struct TargetDescription;
} // namespace Agni

namespace Agni::Project
{
struct ProjectArtifacts;
struct CSourceBuildResult;
} // namespace Agni::Project

namespace Agni::Cli
{
struct CompileResult;
struct CompilerTransport;
struct ProjectOptions;
struct ProjectReport;

#ifdef _WIN32
inline constexpr char k_ExecutableSuffix[] = ".exe";
#else
inline constexpr char k_ExecutableSuffix[] = "";
#endif

enum class CompileKind
{
    Program,
    UnitTests,
    Benchmarks
};

// One worker owns the destination and constructs its own command and output.
struct CompileTask
{
    const Project::Graph& m_Graph;
    const Project::FeatureSets& m_ActiveFeatures;
    std::filesystem::path m_Destination;
    CompileKind m_Kind = CompileKind::Program;
    std::string m_TestFilter = {};
    bool m_SuppressTtyProgress = false;
    std::uint32_t m_DaemonPoolSlot = 0;
    bool m_SkipRun = false;
};

// The driver owns these inputs until every worker has joined. A test program's
// task graph can differ from the graph providing workspace profiles and links.
struct ProjectBuild
{
    const ProjectOptions& m_Options;
    const Project::Graph& m_PackageGraph;
    std::string_view m_Command;
    bool m_Json;
    bool m_Checking;
    bool m_StrictBuild;
    const std::filesystem::path& m_Root;
    const std::filesystem::path& m_CustomCacheRoot;
    const std::filesystem::path& m_EffectiveBuildRoot;
    const std::filesystem::path& m_EffectiveCopyTo;
    const std::vector<std::string>& m_ProfileChain;
    const TargetDescription& m_Selected;
    const Project::LinkInputs& m_ProjectLinks;
    const Project::CSourceBuildResult& m_CsBuild;
    std::span<const std::string> m_InteropLibraries;
    std::span<const std::filesystem::path> m_InteropLibraryDirs = {};
    std::span<const std::filesystem::path> m_InteropArchives;
    const Project::ProjectArtifacts* m_Integration;
    const std::string& m_FuzzDirectory;
    const std::string& m_FuzzTarget;
    const CompilerTransport& m_Transport;

    [[nodiscard]]
    auto Compile(CompileTask task) const -> std::expected<CompileResult, Project::Error>;
    // Record the entry package's compilation on the driver thread. Test
    // workers use Compile directly and return their individual results.
    [[nodiscard]]
    auto CompilePrimary(ProjectReport& report, const Project::FeatureSets& features, std::filesystem::path destination,
                        CompileKind kind, std::string testFilter = {}) const -> std::expected<int, Project::Error>;
};
} // namespace Agni::Cli
