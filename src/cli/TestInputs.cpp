#include "cli/TestInputs.hpp"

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

TestPackage::TestPackage(const Project::Graph& base)
    : base_(base), alias_(base.m_Packages.at(base.m_Entry).m_Name) {
  // Hyphens map to underscores. Names which still aren't identifiers
  // (such as keywords) do not gain an alias.
  std::replace(alias_.begin(), alias_.end(), '-', '_');
  valid_alias_ = Project::ValidAlias(alias_);
}

void TestPackage::AddFeatures(Project::FeatureSets& features) const {
  const auto& id = base_.m_Packages.at(base_.m_Entry).m_Id;
  if (const auto found = features.find(id); found != features.end()) {
    features[id + "_tests"] = found->second;
  }
}

Project::Graph TestPackage::GraphFor(const fs::path& entry,
                                     const fs::path& bundle_directory) const {
  Project::Graph graph = base_;
  const auto& own = graph.m_Packages.at(graph.m_Entry);
  Project::Package program = own;
  program.m_Id = own.m_Id + "_tests";
  program.m_Name = own.m_Name + "-tests";
  if (!bundle_directory.empty()) {
    program.m_Root = bundle_directory;
    program.m_SourceRoot = bundle_directory;
  }
  program.m_Entry = entry;
  if (valid_alias_ && !own.m_Dependencies.contains(alias_)) {
    program.m_Dependencies.emplace(alias_, own.m_Id);
  }
  graph.m_Entry = program.m_Id;
  graph.m_Packages.emplace(program.m_Id, std::move(program));
  return graph;
}
}  // namespace Agni::cli
