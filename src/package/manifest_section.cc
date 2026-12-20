#include "package/manifest_section.h"

#include <filesystem>
#include <memory>
#include <string>

#include "package/error.h"
#include "package/package_graph.h"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
std::shared_ptr<const ProjectInputs> ReadProjectInputs(
    const toml::table& data, const fs::path& root, const fs::path& workspace,
    const ManifestRules& rules) {
  const auto* section = data.get(kProjectSection.name);
  if (!section) return {};
  const auto label = "[" + std::string(kProjectSection.name) + "]";
  if (fs::canonical(root) != fs::canonical(workspace)) {
    throw Error("PKG0001", label + " is a root project build input");
  }
  const auto* table = section->as_table();
  if (!table) throw Error("PKG0001", label + " must be a table");
  return kProjectSection.parse(*table, root, rules);
}
}  // namespace crux::project
