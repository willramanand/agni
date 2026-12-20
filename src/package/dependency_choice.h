#ifndef AGNI_SRC_PACKAGE_DEPENDENCY_CHOICE_H_
#define AGNI_SRC_PACKAGE_DEPENDENCY_CHOICE_H_

#include "registry_source.hpp"
#include <functional>
#include <optional>
#include <string>

namespace crux::project::internal {

struct GitDepSpec {
    std::string url, rev, tag, branch, version, subdir, package;
};


struct GitResolvedChoice {
    std::string rev;
    std::string subdir;
    bool has_subdir = false;
    std::string resolved_tag;
};


using GitResolverFn = std::function<std::optional<GitResolvedChoice>(
    const std::string& requirer_name, const std::string& alias, const GitDepSpec& spec)>;


struct RegistryDepSpec {
    std::string registry;
    std::string package;
    std::string version;
};


struct RegistryResolvedChoice {
    std::string version;
    std::string archive_sha256;
    std::string tree_blake3;
    RegistryConfig cfg;
};


using RegistryResolverFn = std::function<std::optional<RegistryResolvedChoice>(
    const std::string& requirer_name, const std::string& alias, const RegistryDepSpec& spec)>;


} // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_DEPENDENCY_CHOICE_H_
