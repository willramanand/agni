#pragma once

#include <expected>
#include <filesystem>
#include <memory>

#include "git_source.hpp"
#include "package/DependencyChoice.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

[[nodiscard]]
auto ReadPackage(GitFetch gitFetch, const std::filesystem::path& root, const std::filesystem::path& workspace,
                 const std::filesystem::path& logicalRoot = {}, const std::filesystem::path& workspaceLogical = {},
                 const toml::table* replacement = nullptr, const GitResolverFn* gitResolver = nullptr,
                 bool resolveDependencies = true, const RegistryResolverFn* registryResolver = nullptr,
                 std::shared_ptr<const ProjectInputs>* applicationInputs = nullptr) -> std::expected<Package, Error>;

} // namespace Agni::Project::Internal
