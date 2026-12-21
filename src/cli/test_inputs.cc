#include "cli/test_inputs.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Discovery.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::cli {
namespace fs = std::filesystem;

std::vector<fs::path> CollectTestPrograms(const fs::path& root) {
  std::vector<fs::path> found;
  const auto directory = root / "tests";
  std::error_code ec;
  if (fs::is_directory(directory, ec) && !ec) {
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end;
         it.increment(ec)) {
      std::error_code entry_ec;
      if (it->is_regular_file(entry_ec) && !entry_ec &&
          it->path().extension() == ".agni") {
        found.push_back(it->path());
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
}  // namespace Agni::cli
