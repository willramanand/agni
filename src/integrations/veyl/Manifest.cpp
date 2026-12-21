#include "integrations/veyl/Manifest.hpp"

#include <expected>
#include <filesystem>
#include <memory>
#include <string_view>
#include <system_error>

#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "package/ManifestSection.hpp"
#include "package/PackageGraph.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "toml_include.hpp"

namespace Agni::project {
namespace fs = std::filesystem;
namespace {
std::expected<std::shared_ptr<const ProjectInputs>, Error> ParseSection(
    const toml::table& table, const fs::path& root,
    const ManifestRules& rules) {
  for (const auto& [key, value] : table) {
    if ((key.str() != "project" && key.str() != "module" &&
         key.str() != "assets" && key.str() != "models") ||
        !value.is_string()) {
      return internal::PackageError(
          "PKG0001",
          "[veyl] accepts project, module, assets and models strings only");
    }
  }
  auto opts = std::make_shared<ProjectInputs>();
  auto proj_key = rules.required(table, "project");
  if (!proj_key) return std::unexpected(proj_key.error());
  auto proj_path = rules.contained(root, *proj_key);
  if (!proj_path) return std::unexpected(proj_path.error());
  opts->project = std::move(*proj_path);
  std::error_code ec;
  if (opts->project.extension() != ".json" ||
      !fs::is_regular_file(opts->project, ec) || ec) {
    return internal::PackageError(
        "PKG0001", "[veyl].project must name a UIX project JSON file");
  }
  if (table.contains("module")) {
    auto mod = rules.required(table, "module");
    if (!mod) return std::unexpected(mod.error());
    opts->module = std::move(*mod);
    if (!rules.identifier(opts->module) || opts->module == "std" ||
        opts->module == "veyl" || opts->module == "veyl_types") {
      return internal::PackageError(
          "PKG0001", "[veyl].module must be a non-reserved module identifier");
    }
  }
  if (table.contains("assets")) {
    const auto mode = rules.required(table, "assets");
    if (!mode) return std::unexpected(mode.error());
    if (*mode == "embed") {
      opts->assets = ProjectInputs::Assets::kEmbed;
    } else if (*mode == "external") {
      opts->assets = ProjectInputs::Assets::kExternal;
    } else {
      return internal::PackageError("PKG0001",
                                    "[veyl].assets must be embed or external");
    }
  }
  if (table.contains("models")) {
    auto models_key = rules.required(table, "models");
    if (!models_key) return std::unexpected(models_key.error());
    auto models_path = rules.contained(root, *models_key);
    if (!models_path) return std::unexpected(models_path.error());
    opts->models = std::move(*models_path);
    if (opts->models.extension() != ".toml" ||
        !fs::is_regular_file(opts->models, ec) || ec) {
      return internal::PackageError(
          "PKG0001", "[veyl].models must name a model selector TOML file");
    }
  }

  return opts;
}
}  // namespace
const ManifestSection kProjectSection{"veyl", ParseSection};
}  // namespace Agni::project

namespace Agni::Project {
const std::string_view k_GeneratedSourceTree = project::kGeneratedTree;
}  // namespace Agni::Project
