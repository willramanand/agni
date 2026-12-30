#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "package/Resolve.hpp"
#include "package/SourceWalk.hpp"

namespace
{
namespace Fs = std::filesystem;
namespace Project = Agni::Project;

void CheckFeatureClosure(std::string& error)
{
    Project::Graph graph;
    graph.m_Entry = "app";
    auto& app = graph.m_Packages["app"];
    app.m_Name = "app";
    app.m_Dependencies.emplace("lib", "lib-id");
    auto& request = app.m_Requirements["lib"];
    request.m_DefaultFeatures = false;
    request.m_Features = {"explicit"};
    app.m_Features = {{"first", {"second", "lib/selected"}}, {"second", {"first"}}};
    app.m_DefaultFeatures = {"first"};
    auto& lib = graph.m_Packages["lib-id"];
    lib.m_Name = "lib";
    lib.m_Features = {{"selected", {}}, {"explicit", {}}, {"other", {}}};
    lib.m_DefaultFeatures = {"other"};
    const auto k_DefaultFeatures = Project::TryResolveFeatures(graph, {});
    if (!k_DefaultFeatures.has_value() ||
        *k_DefaultFeatures != Project::FeatureSets{{"app", {"first", "second"}}, {"lib-id", {"explicit", "selected"}}})
    {
        error = "cyclic features or dependency defaults";
        return;
    }
    Project::FeatureRequest options;
    options.m_Defaults = false;
    const auto k_NoDefaults = Project::TryResolveFeatures(graph, options);
    if (!k_NoDefaults.has_value() || *k_NoDefaults != Project::FeatureSets{{"lib-id", {"explicit"}}})
    {
        error = "feature propagation without defaults";
        return;
    }
    options.m_Features = {"missing"};
    const auto k_Missing = Project::TryResolveFeatures(graph, options);
    if (k_Missing.has_value())
    {
        error = "unknown feature accepted";
        return;
    }
    if (k_Missing.error().m_Code != "PKG0001" || std::string(k_Missing.error().what()) !=
                                                     "--features names a feature 'missing' that package app does "
                                                     "not declare in [features]")
    {
        error = "feature diagnostic changed";
        return;
    }
}

auto Write(const Fs::path& file, const std::string& text, std::string& error) -> bool
{
    Fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << text;
    out.close();
    if (!out.good())
    {
        error = "writing package fixture";
        return false;
    }
    return true;
}

void CheckLocalGraph(const Fs::path& root, std::string& error)
{
    const auto k_App = root / "app";
    const auto k_Library = root / "lib";
    const auto k_Created = Project::TryCreateProject(k_Library, true);
    if (!k_Created.has_value())
    {
        error = k_Created.error().what();
        return;
    }
    if (!Write(k_App / "agni.toml",
               "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
               "entry = \"src/main.agni\"\n[dependencies]\n"
               "lib = { path = \"../lib\" }\n",
               error) ||
        !Write(k_App / "src/main.agni", "module main;\nfn main(): i32 { return 0; }\n", error) ||
        !Write(k_App / "src/sub/extra.agni", "module sub::extra;\n", error) ||
        !Write(k_App / "src/nested/agni.toml", "", error) || !Write(k_App / "src/nested/lib.agni", "", error) ||
        !Write(k_App / "src/.build/other.agni", "", error) || !Write(k_App / "src/vendor/other.agni", "", error) ||
        !Write(k_App / "tests/test.agni", "", error) || !Write(k_App / "examples/example.agni", "", error))
    {
        return;
    }
    const auto k_First = Project::TryResolve(k_App, false, true, true);
    if (!k_First.has_value())
    {
        error = k_First.error().what();
        return;
    }
    if (k_First->m_ReusedLock || k_First->m_Packages.size() != 2)
    {
        error = "fresh graph";
        return;
    }
    const auto k_Locked = Project::TryResolve(k_App, true, false, true);
    if (!k_Locked.has_value())
    {
        error = k_Locked.error().what();
        return;
    }
    const auto k_FirstPlan = Project::TryRenderSourcePlan(*k_First);
    const auto k_LockedPlan = Project::TryRenderSourcePlan(*k_Locked);
    if (!k_FirstPlan.has_value() || !k_LockedPlan.has_value())
    {
        error = "rendering source plan failed";
        return;
    }
    if (!k_Locked->m_ReusedLock || Project::RenderGraphJson(*k_First) != Project::RenderGraphJson(*k_Locked) ||
        *k_FirstPlan != *k_LockedPlan)
    {
        error = "locked graph changed";
        return;
    }
    const auto& entry = k_Locked->m_Packages.at(k_Locked->m_Entry);
    const auto k_Modules = Project::TryModuleSources(entry);
    if (!k_Modules.has_value() ||
        *k_Modules != std::vector<Fs::path>{k_App / "src/main.agni", k_App / "src/sub/extra.agni"})
    {
        error = "module walk crossed package boundary or lost ordering";
        return;
    }
    const auto k_Walked = Project::TryDiscoverPackageSources(k_App);
    if (!k_Walked.has_value() ||
        *k_Walked != std::vector<Fs::path>{k_App / "examples/example.agni", k_App / "src/main.agni",
                                           k_App / "src/sub/extra.agni", k_App / "tests/test.agni"})
    {
        error = "format walk missed tests or examples";
        return;
    }
}

} // namespace

// Standard main signature requires char**. NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        std::fprintf(stderr, "%s\n", "expected one scratch directory");
        return 1;
    }
    std::string error;
    CheckFeatureClosure(error);
    if (!error.empty())
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const auto k_Root = Fs::absolute(argv[1]);
    if (!Fs::create_directory(k_Root))
    {
        std::fprintf(stderr, "%s\n", "scratch directory already exists");
        return 1;
    }
    CheckLocalGraph(Fs::canonical(k_Root), error);
    Fs::remove_all(k_Root);
    if (!error.empty())
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    return 0;
}
