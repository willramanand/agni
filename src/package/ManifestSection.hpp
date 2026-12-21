#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::Project
{
struct ProjectInputs;

// Package-owned validators. The integration borrows the table only while
// parsing and stores validated values independently of the manifest.
struct ManifestRules
{
    std::expected<std::string, Error> (*m_Required)(const toml::table&, const std::string&);
    std::expected<std::filesystem::path, Error> (*m_Contained)(const std::filesystem::path&, const std::string&);
    bool (*m_Identifier)(std::string_view);
};

struct ManifestSection
{
    std::string_view m_Name;
    std::expected<std::shared_ptr<const ProjectInputs>, Error> (*m_Parse)(const toml::table&,
                                                                          const std::filesystem::path&,
                                                                          const ManifestRules&);
};

// One closed built-in section, supplied at link time by the application.
extern const ManifestSection k_ProjectSection;
auto ReadProjectInputs(const toml::table& data, const std::filesystem::path& root,
                       const std::filesystem::path& workspace, const ManifestRules& rules)
    -> std::expected<std::shared_ptr<const ProjectInputs>, Error>;
} // namespace Agni::Project
