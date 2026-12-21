#pragma once

#include <expected>
#include <filesystem>
#include <memory>

#include "git_source.hpp"
#include "package/DependencyChoice.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

[[nodiscard]] std::expected<Package, Error> ReadPackage(
    GitFetch git_fetch, const std::filesystem::path& root,
    const std::filesystem::path& workspace,
    const std::filesystem::path& logical_root = {},
    const std::filesystem::path& workspace_logical = {},
    const toml::table* replacement = nullptr,
    const GitResolverFn* git_resolver = nullptr,
    bool resolve_dependencies = true,
    const RegistryResolverFn* registry_resolver = nullptr,
    std::shared_ptr<const ProjectInputs>* application_inputs = nullptr);

}  // namespace Agni::project::internal
