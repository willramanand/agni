#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <stdexcept>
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

void Check(bool ok, const char* message)
{
    if (!ok)
    {
        throw std::runtime_error(message);
    }
}

void CheckFeatureClosure()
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
    Check(k_DefaultFeatures.has_value() &&
              *k_DefaultFeatures ==
                  Project::FeatureSets{{"app", {"first", "second"}}, {"lib-id", {"explicit", "selected"}}},
          "cyclic features or dependency defaults");
    Project::FeatureRequest options;
    options.m_Defaults = false;
    const auto k_NoDefaults = Project::TryResolveFeatures(graph, options);
    Check(k_NoDefaults.has_value() && *k_NoDefaults == Project::FeatureSets{{"lib-id", {"explicit"}}},
          "feature propagation without defaults");
    options.m_Features = {"missing"};
    const auto k_Missing = Project::TryResolveFeatures(graph, options);
    Check(!k_Missing.has_value(), "unknown feature accepted");
    Check(k_Missing.error().m_Code == "PKG0001" && std::string(k_Missing.error().what()) ==
                                                       "--features names a feature 'missing' that package app does "
                                                       "not declare in [features]",
          "feature diagnostic changed");
}

void Write(const Fs::path& file, const std::string& text)
{
    Fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << text;
    out.close();
    Check(out.good(), "writing package fixture");
}

void CheckLocalGraph(const Fs::path& root)
{
    const auto k_App = root / "app";
    const auto k_Library = root / "lib";
    const auto k_Created = Project::TryCreateProject(k_Library, true);
    Check(k_Created.has_value(), k_Created ? "" : k_Created.error().what());
    Write(k_App / "agni.toml", "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
                               "entry = \"src/main.agni\"\n[dependencies]\n"
                               "lib = { path = \"../lib\" }\n");
    Write(k_App / "src/main.agni", "module main;\nfn main(): i32 { return 0; }\n");
    Write(k_App / "src/sub/extra.agni", "module sub::extra;\n");
    Write(k_App / "src/nested/agni.toml", "");
    Write(k_App / "src/nested/lib.agni", "");
    Write(k_App / "src/.build/other.agni", "");
    Write(k_App / "src/vendor/other.agni", "");
    Write(k_App / "tests/test.agni", "");
    Write(k_App / "examples/example.agni", "");
    const auto k_First = Project::TryResolve(k_App, false, true, true);
    Check(k_First.has_value(), k_First ? "" : k_First.error().what());
    Check(!k_First->m_ReusedLock && k_First->m_Packages.size() == 2, "fresh graph");
    const auto k_Locked = Project::TryResolve(k_App, true, false, true);
    Check(k_Locked.has_value(), k_Locked ? "" : k_Locked.error().what());
    const auto k_FirstPlan = Project::TryRenderSourcePlan(*k_First);
    const auto k_LockedPlan = Project::TryRenderSourcePlan(*k_Locked);
    Check(k_FirstPlan.has_value() && k_LockedPlan.has_value(), "rendering source plan failed");
    Check(k_Locked->m_ReusedLock && Project::RenderGraphJson(*k_First) == Project::RenderGraphJson(*k_Locked) &&
              *k_FirstPlan == *k_LockedPlan,
          "locked graph changed");
    const auto& entry = k_Locked->m_Packages.at(k_Locked->m_Entry);
    const auto k_Modules = Project::TryModuleSources(entry);
    Check(k_Modules.has_value() &&
              *k_Modules == std::vector<Fs::path>{k_App / "src/main.agni", k_App / "src/sub/extra.agni"},
          "module walk crossed package boundary or lost ordering");
    const auto k_Walked = Project::TryDiscoverPackageSources(k_App);
    Check(k_Walked.has_value() &&
              *k_Walked == std::vector<Fs::path>{k_App / "examples/example.agni", k_App / "src/main.agni",
                                                 k_App / "src/sub/extra.agni", k_App / "tests/test.agni"},
          "format walk missed tests or examples");
}

} // namespace

auto main(int argc, char** argv) -> int
{
    try
    {
        Check(argc == 2, "expected one scratch directory");
        CheckFeatureClosure();
        const auto k_Root = Fs::absolute(argv[1]);
        Check(Fs::create_directory(k_Root), "scratch directory already exists");
        try
        {
            CheckLocalGraph(Fs::canonical(k_Root));
        }
        catch (...)
        {
            Fs::remove_all(k_Root);
            throw;
        }
        Fs::remove_all(k_Root);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
