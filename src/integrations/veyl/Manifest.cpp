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

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
auto ParseSection(const toml::table& table, const Fs::path& root, const ManifestRules& rules)
    -> std::expected<std::shared_ptr<const ProjectInputs>, Error>
{
    for (const auto& [key, value] : table)
    {
        if ((key.str() != "project" && key.str() != "module" && key.str() != "assets" && key.str() != "models") ||
            !value.is_string())
        {
            return Internal::PackageError("PKG0001", "[veyl] accepts project, module, assets and models strings only");
        }
    }
    auto opts = std::make_shared<ProjectInputs>();
    auto projKey = rules.m_Required(table, "project");
    if (!projKey)
    {
        return std::unexpected(projKey.error());
    }
    auto projPath = rules.m_Contained(root, *projKey);
    if (!projPath)
    {
        return std::unexpected(projPath.error());
    }
    opts->m_Project = std::move(*projPath);
    std::error_code ec;
    if (opts->m_Project.extension() != ".json" || !Fs::is_regular_file(opts->m_Project, ec) || ec)
    {
        return Internal::PackageError("PKG0001", "[veyl].project must name a UIX project JSON file");
    }
    if (table.contains("module"))
    {
        auto mod = rules.m_Required(table, "module");
        if (!mod)
        {
            return std::unexpected(mod.error());
        }
        opts->m_Module = std::move(*mod);
        if (!rules.m_Identifier(opts->m_Module) || opts->m_Module == "std" || opts->m_Module == "veyl" ||
            opts->m_Module == "veyl_types")
        {
            return Internal::PackageError("PKG0001", "[veyl].module must be a non-reserved module identifier");
        }
    }
    if (table.contains("assets"))
    {
        const auto k_Mode = rules.m_Required(table, "assets");
        if (!k_Mode)
        {
            return std::unexpected(k_Mode.error());
        }
        if (*k_Mode == "embed")
        {
            opts->m_Assets = ProjectInputs::Assets::Embed;
        }
        else if (*k_Mode == "external")
        {
            opts->m_Assets = ProjectInputs::Assets::External;
        }
        else
        {
            return Internal::PackageError("PKG0001", "[veyl].assets must be embed or external");
        }
    }
    if (table.contains("models"))
    {
        auto modelsKey = rules.m_Required(table, "models");
        if (!modelsKey)
        {
            return std::unexpected(modelsKey.error());
        }
        auto modelsPath = rules.m_Contained(root, *modelsKey);
        if (!modelsPath)
        {
            return std::unexpected(modelsPath.error());
        }
        opts->m_Models = std::move(*modelsPath);
        if (opts->m_Models.extension() != ".toml" || !Fs::is_regular_file(opts->m_Models, ec) || ec)
        {
            return Internal::PackageError("PKG0001", "[veyl].models must name a model selector TOML file");
        }
    }

    return opts;
}
} // namespace
const ManifestSection k_ProjectSection{"veyl", ParseSection};
} // namespace Agni::Project

namespace Agni::Project
{
const std::string_view k_GeneratedSourceTree = Project::k_GeneratedTree;
} // namespace Agni::Project
