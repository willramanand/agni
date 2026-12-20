#ifndef AGNI_SRC_PACKAGE_MANIFEST_H_
#define AGNI_SRC_PACKAGE_MANIFEST_H_

#include <memory>
#include "git_source.hpp"
#include "package/dependency_choice.h"
#include "project.hpp"
#include "toml_include.hpp"

namespace crux::project::internal {

Package ReadPackage(GitFetch git_fetch, const fs::path& root, const fs::path& workspace,
                   const fs::path& logical_root = {}, const fs::path& workspace_logical = {},
                   const toml::table* replacement = nullptr,
                   const GitResolverFn* git_resolver = nullptr, bool resolve_dependencies = true,
                   const RegistryResolverFn* registry_resolver = nullptr,
                   std::shared_ptr<const ProjectInputs>* application_inputs = nullptr);


} // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_MANIFEST_H_
