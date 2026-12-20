#include "integrations/veyl/manifest.h"

#include <filesystem>
#include <memory>
#include <string_view>

#include "package/manifest_section.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "support/generated_source_tree.h"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
namespace {
std::shared_ptr<const ProjectInputs> ParseSection(const toml::table& table,
                                                  const fs::path& root,
                                                  const ManifestRules& rules) {
  for (const auto& [key, value] : table) {
    if ((key.str() != "project" && key.str() != "module" &&
         key.str() != "assets" && key.str() != "models") ||
        !value.is_string()) {
      throw Error(
          "PKG0001",
          "[veyl] accepts project, module, assets and models strings only");
    }
  }
  auto opts = std::make_shared<ProjectInputs>();
  opts->project = rules.contained(root, rules.required(table, "project"));
  if (opts->project.extension() != ".json" ||
      !fs::is_regular_file(opts->project)) {
    throw Error("PKG0001", "[veyl].project must name a UIX project JSON file");
  }
  if (table.contains("module")) {
    opts->module = rules.required(table, "module");
    if (!rules.identifier(opts->module) || opts->module == "std" ||
        opts->module == "veyl" || opts->module == "veyl_types") {
      throw Error("PKG0001",
                  "[veyl].module must be a non-reserved module identifier");
    }
  }
  if (table.contains("assets")) {
    const auto mode = rules.required(table, "assets");
    if (mode == "embed") {
      opts->assets = ProjectInputs::Assets::kEmbed;
    } else if (mode == "external") {
      opts->assets = ProjectInputs::Assets::kExternal;
    } else {
      throw Error("PKG0001", "[veyl].assets must be embed or external");
    }
  }
  if (table.contains("models")) {
    opts->models = rules.contained(root, rules.required(table, "models"));
    if (opts->models.extension() != ".toml" ||
        !fs::is_regular_file(opts->models)) {
      throw Error("PKG0001",
                  "[veyl].models must name a model selector TOML file");
    }
  }

  return opts;
}
}  // namespace
const std::string_view kGeneratedSourceTree = kGeneratedTree;
const ManifestSection kProjectSection{"veyl", ParseSection};
}  // namespace crux::project
