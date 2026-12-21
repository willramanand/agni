#include "package/ManifestSection.hpp"

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::project {
namespace fs = std::filesystem;
std::expected<std::shared_ptr<const ProjectInputs>, Error> ReadProjectInputs(
    const toml::table& data, const fs::path& root, const fs::path& workspace,
    const ManifestRules& rules) {
  const auto* section = data.get(kProjectSection.name);
  if (!section) return std::shared_ptr<const ProjectInputs>{};
  const auto label = "[" + std::string(kProjectSection.name) + "]";
  std::error_code root_ec;
  const auto canon_root = fs::canonical(root, root_ec);
  std::error_code ws_ec;
  const auto canon_ws = fs::canonical(workspace, ws_ec);
  if (root_ec || ws_ec) {
    return internal::PackageError("PKG0002", "cannot resolve directory");
  }
  if (canon_root != canon_ws) {
    return internal::PackageError("PKG0001",
                                  label + " is a root project build input");
  }
  const auto* table = section->as_table();
  if (!table) {
    return internal::PackageError("PKG0001", label + " must be a table");
  }
  return kProjectSection.parse(*table, root, rules);
}
}  // namespace Agni::project
