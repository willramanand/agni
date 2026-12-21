#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "toml_include.hpp"

namespace Agni::Project::Internal
{

struct GitKeepPin
{
    std::string m_Rev;
    std::string m_Name;
    std::vector<std::string> m_Tags;
    std::vector<std::string> m_Branches;
};

struct RegistryKeepPin
{
    std::string m_Version;
    std::string m_ArchiveSha256;
    std::string m_Checksum;
};

auto ExtractLockPins(const toml::table& lockData, const std::filesystem::path& scopeRoot,
                     const std::filesystem::path& scopeLogicalRoot, const std::filesystem::path& root,
                     const std::string& excludeAlias = {}, std::string* excludedRevOut = nullptr,
                     std::map<std::pair<std::string, std::string>, RegistryKeepPin>* regPinsOut = nullptr)
    -> std::map<std::pair<std::string, std::string>, GitKeepPin>;

} // namespace Agni::Project::Internal
