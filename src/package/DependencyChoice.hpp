#pragma once

#include <expected>
#include <functional>
#include <optional>
#include <string>

#include "package/Error.hpp"
#include "registry_source.hpp"

namespace Agni::Project::Internal
{

struct GitDepSpec
{
    std::string m_Url, m_Rev, m_Tag, m_Branch, m_Version, m_Subdir, m_Package;
};

struct GitResolvedChoice
{
    std::string m_Rev;
    std::string m_Subdir;
    bool m_HasSubdir = false;
    std::string m_ResolvedTag;
};

using GitResolverFn = std::function<std::expected<std::optional<GitResolvedChoice>, Error>(
    const std::string& requirerName, const std::string& alias, const GitDepSpec& spec)>;

struct RegistryDepSpec
{
    std::string m_Registry;
    std::string m_Package;
    std::string m_Version;
};

struct RegistryResolvedChoice
{
    std::string m_Version;
    std::string m_ArchiveSha256;
    std::string m_TreeBlake3;
    RegistryConfig m_Cfg;
};

using RegistryResolverFn = std::function<std::expected<std::optional<RegistryResolvedChoice>, Error>(
    const std::string& requirerName, const std::string& alias, const RegistryDepSpec& spec)>;

} // namespace Agni::Project::Internal
