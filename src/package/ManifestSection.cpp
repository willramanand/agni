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

namespace Agni::Project
{
namespace Fs = std::filesystem;
auto ReadProjectInputs(const toml::table& data, const Fs::path& root, const Fs::path& workspace,
                       const ManifestRules& rules) -> std::expected<std::shared_ptr<const ProjectInputs>, Error>
{
    const auto* section = data.get(k_ProjectSection.m_Name);
    if (!section)
    {
        return std::shared_ptr<const ProjectInputs>{};
    }
    const auto k_Label = "[" + std::string(k_ProjectSection.m_Name) + "]";
    std::error_code rootEc;
    const auto k_CanonRoot = Fs::canonical(root, rootEc);
    std::error_code wsEc;
    const auto k_CanonWs = Fs::canonical(workspace, wsEc);
    if (rootEc || wsEc)
    {
        return Internal::PackageError("PKG0002", "cannot resolve directory");
    }
    if (k_CanonRoot != k_CanonWs)
    {
        return Internal::PackageError("PKG0001", k_Label + " is a root project build input");
    }
    const auto* table = section->as_table();
    if (!table)
    {
        return Internal::PackageError("PKG0001", k_Label + " must be a table");
    }
    return k_ProjectSection.m_Parse(*table, root, rules);
}
} // namespace Agni::Project
