#include "cli/test_inputs.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "package/discovery.h"
#include "package/features.h"
#include "package/package_graph.h"

namespace crux::cli {
namespace fs = std::filesystem;

std::vector<fs::path> CollectTestPrograms(const fs::path& root) {
  std::vector<fs::path> found;
  const auto directory = root / "tests";
  if (fs::is_directory(directory)) {
    for (const auto& file : fs::directory_iterator(directory)) {
      if (file.is_regular_file() && file.path().extension() == ".agni") {
        found.push_back(file.path());
      }
    }
  }
  std::sort(found.begin(), found.end());
  return found;
}

TestPackage::TestPackage(const project::Graph& base)
    : base_(base), alias_(base.packages.at(base.entry).name) {
  // Hyphens map to underscores. Names which still aren't identifiers
  // (such as keywords) do not gain an alias.
  std::replace(alias_.begin(), alias_.end(), '-', '_');
  valid_alias_ = project::ValidAlias(alias_);
}

void TestPackage::AddFeatures(project::FeatureSets& features) const {
  const auto& id = base_.packages.at(base_.entry).id;
  if (const auto found = features.find(id); found != features.end()) {
    features[id + "_tests"] = found->second;
  }
}

project::Graph TestPackage::GraphFor(const fs::path& entry,
                                     const fs::path& bundle_directory) const {
  project::Graph graph = base_;
  const auto& own = graph.packages.at(graph.entry);
  project::Package program = own;
  program.id = own.id + "_tests";
  program.name = own.name + "-tests";
  if (!bundle_directory.empty()) {
    program.root = bundle_directory;
    program.source_root = bundle_directory;
  }
  program.entry = entry;
  if (valid_alias_ && !own.dependencies.contains(alias_)) {
    program.dependencies.emplace(alias_, own.id);
  }
  graph.entry = program.id;
  graph.packages.emplace(program.id, std::move(program));
  return graph;
}
}  // namespace crux::cli
