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

namespace {
namespace fs = std::filesystem;
namespace project = Agni::project;

void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

void CheckFeatureClosure() {
  project::Graph graph;
  graph.entry = "app";
  auto& app = graph.packages["app"];
  app.name = "app";
  app.dependencies.emplace("lib", "lib-id");
  auto& request = app.requirements["lib"];
  request.default_features = false;
  request.features = {"explicit"};
  app.features = {{"first", {"second", "lib/selected"}}, {"second", {"first"}}};
  app.default_features = {"first"};
  auto& lib = graph.packages["lib-id"];
  lib.name = "lib";
  lib.features = {{"selected", {}}, {"explicit", {}}, {"other", {}}};
  lib.default_features = {"other"};
  const auto default_features = project::TryResolveFeatures(graph, {});
  Check(default_features.has_value() &&
            *default_features ==
                project::FeatureSets{{"app", {"first", "second"}},
                                     {"lib-id", {"explicit", "selected"}}},
        "cyclic features or dependency defaults");
  project::FeatureRequest options;
  options.defaults = false;
  const auto no_defaults = project::TryResolveFeatures(graph, options);
  Check(no_defaults.has_value() &&
            *no_defaults == project::FeatureSets{{"lib-id", {"explicit"}}},
        "feature propagation without defaults");
  options.features = {"missing"};
  const auto missing = project::TryResolveFeatures(graph, options);
  Check(!missing.has_value(), "unknown feature accepted");
  Check(missing.error().code == "PKG0001" &&
            std::string(missing.error().what()) ==
                "--features names a feature 'missing' that package app does "
                "not declare in [features]",
        "feature diagnostic changed");
}

void Write(const fs::path& file, const std::string& text) {
  fs::create_directories(file.parent_path());
  std::ofstream out(file, std::ios::binary);
  out << text;
  out.close();
  Check(out.good(), "writing package fixture");
}

void CheckLocalGraph(const fs::path& root) {
  const auto app = root / "app";
  const auto library = root / "lib";
  const auto created = project::TryCreateProject(library, true);
  Check(created.has_value(), created ? "" : created.error().what());
  Write(app / "agni.toml",
        "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
        "entry = \"src/main.agni\"\n[dependencies]\n"
        "lib = { path = \"../lib\" }\n");
  Write(app / "src/main.agni", "module main;\nfn main(): i32 { return 0; }\n");
  Write(app / "src/sub/extra.agni", "module sub::extra;\n");
  Write(app / "src/nested/agni.toml", "");
  Write(app / "src/nested/lib.agni", "");
  Write(app / "src/.build/other.agni", "");
  Write(app / "src/vendor/other.agni", "");
  Write(app / "tests/test.agni", "");
  Write(app / "examples/example.agni", "");
  const auto first = project::TryResolve(app, false, true, true);
  Check(first.has_value(), first ? "" : first.error().what());
  Check(!first->reused_lock && first->packages.size() == 2, "fresh graph");
  const auto locked = project::TryResolve(app, true, false, true);
  Check(locked.has_value(), locked ? "" : locked.error().what());
  const auto first_plan = project::TryRenderSourcePlan(*first);
  const auto locked_plan = project::TryRenderSourcePlan(*locked);
  Check(first_plan.has_value() && locked_plan.has_value(),
        "rendering source plan failed");
  Check(locked->reused_lock &&
            project::RenderGraphJson(*first) ==
                project::RenderGraphJson(*locked) &&
            *first_plan == *locked_plan,
        "locked graph changed");
  const auto& entry = locked->packages.at(locked->entry);
  const auto modules = project::TryModuleSources(entry);
  Check(modules.has_value() &&
            *modules == std::vector<fs::path>{app / "src/main.agni",
                                              app / "src/sub/extra.agni"},
        "module walk crossed package boundary or lost ordering");
  const auto walked = project::TryDiscoverPackageSources(app);
  Check(walked.has_value() &&
            *walked ==
                std::vector<fs::path>{
                    app / "examples/example.agni", app / "src/main.agni",
                    app / "src/sub/extra.agni", app / "tests/test.agni"},
        "format walk missed tests or examples");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    Check(argc == 2, "expected one scratch directory");
    CheckFeatureClosure();
    const auto root = fs::absolute(argv[1]);
    Check(fs::create_directory(root), "scratch directory already exists");
    try {
      CheckLocalGraph(fs::canonical(root));
    } catch (...) {
      fs::remove_all(root);
      throw;
    }
    fs::remove_all(root);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
