#include "package/Pins.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/Error.hpp"
#include "package/GraphChecks.hpp"
#include "package/LockFormat.hpp"
#include "package/Paths.hpp"
#include "registry_source.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;

auto ExtractLockPins(const toml::table& lockData, const Fs::path& scopeRoot, const Fs::path& scopeLogicalRoot,
                     const Fs::path& root, const std::string& excludeAlias, std::string* excludedRevOut,
                     std::map<std::pair<std::string, std::string>, RegistryKeepPin>* regPinsOut)
    -> std::map<std::pair<std::string, std::string>, GitKeepPin>
{
    std::map<std::pair<std::string, std::string>, GitKeepPin> pins;
    if (regPinsOut)
    {
        regPinsOut->clear();
    }
    const auto* rows = lockData["packages"].as_array();
    if (!rows)
    {
        return pins;
    }
    std::optional<std::pair<std::string, std::string>> excludedSource;
    std::optional<std::pair<std::string, std::string>> excludedRegSource;
    std::map<std::string, const toml::table*> byId;
    for (const auto& node : *rows)
    {
        if (const auto* row = node.as_table())
        {
            if (const auto k_Id = (*row)["id"].value<std::string>())
            {
                byId.emplace(*k_Id, row);
            }
        }
    }
    if (!excludeAlias.empty())
    {
        const auto k_RootRel = PortablePath(NormalizeLogical(root), scopeLogicalRoot);
        for (const auto& node : *rows)
        {
            const auto* row = node.as_table();
            if (!row || (*row)["source"].value<std::string>() != std::optional<std::string>("path"))
            {
                continue;
            }
            const auto k_P = (*row)["path"].value<std::string>();
            if (!k_P || (*k_P != k_RootRel && !(root == scopeRoot && *k_P == ".")))
            {
                continue;
            }
            if (const auto* deps = (*row)["dependencies"].as_table())
            {
                if (const auto k_TargetId = (*deps)[excludeAlias].value<std::string>())
                {
                    if (const auto k_It = byId.find(*k_TargetId); k_It != byId.end())
                    {
                        const auto k_Src = (*k_It->second)["source"].value<std::string>().value_or("");
                        if (k_Src == "registry")
                        {
                            const auto k_Reg = (*k_It->second)["registry"].value<std::string>();
                            const auto k_Nm = (*k_It->second)["name"].value<std::string>();
                            if (k_Reg && k_Nm)
                            {
                                excludedRegSource = std::pair{*k_Reg, *k_Nm};
                            }
                        }
                        else
                        {
                            const auto k_G = (*k_It->second)["git"].value<std::string>();
                            const auto k_R = (*k_It->second)["rev"].value<std::string>();
                            const auto k_S = (*k_It->second)["subdir"].value<std::string>().value_or("");
                            if (k_G && k_R)
                            {
                                excludedSource = std::pair{*k_G, k_S};
                                if (excludedRevOut)
                                {
                                    *excludedRevOut = *k_R;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    std::set<std::pair<std::string, std::string>> dupPkgKeys;
    for (const auto& node : *rows)
    {
        const auto* row = node.as_table();
        if (!row)
        {
            continue;
        }
        const auto k_Src = (*row)["source"].value<std::string>().value_or("");
        if (k_Src == "registry" && regPinsOut)
        {
            const auto k_Reg = (*row)["registry"].value<std::string>();
            const auto k_Name = (*row)["name"].value<std::string>();
            const auto k_Ver = (*row)["version"].value<std::string>();
            const auto k_Sha = (*row)["archive_sha256"].value<std::string>();
            const auto k_Sum = (*row)["checksum"].value<std::string>();
            if (k_Reg && k_Name && k_Ver && k_Sha && k_Sum && valid_registry_url(*k_Reg) &&
                valid_registry_package_name(*k_Name) && parse_semver(*k_Ver) && ValidLockChecksum(*k_Sha) &&
                ValidLockChecksum(*k_Sum))
            {
                const auto k_Rkey = std::pair{*k_Reg, *k_Name};
                if (!excludedRegSource || *excludedRegSource != k_Rkey)
                {
                    regPinsOut->emplace(k_Rkey, RegistryKeepPin{*k_Ver, *k_Sha, *k_Sum});
                }
            }
            continue;
        }
        if (k_Src != "git")
        {
            continue;
        }
        const auto k_Git = (*row)["git"].value<std::string>();
        const auto k_Rev = (*row)["rev"].value<std::string>();
        const auto k_Name = (*row)["name"].value<std::string>().value_or("");
        const auto k_Subdir = (*row)["subdir"].value<std::string>().value_or("");
        if (!k_Git || !k_Rev || !valid_git_url(*k_Git) || !valid_git_rev(*k_Rev) ||
            (!k_Subdir.empty() && !LockedSubdir(k_Subdir)))
        {
            continue;
        }
        if (excludedSource && *excludedSource == std::pair{*k_Git, k_Subdir})
        {
            continue;
        }
        auto tags = ReadLockGitRefs(*row, "tag", "tags", "invalid locked git tag");
        auto branches = ReadLockGitRefs(*row, "branch", "branches", "invalid locked git branch");
        if (!tags || !branches)
        {
            continue;
        }
        const GitKeepPin k_Pin{*k_Rev, k_Name, std::move(*tags), std::move(*branches)};
        pins[{*k_Git, k_Subdir.empty() ? std::string{} : "subdir:" + k_Subdir}] = k_Pin;
        if (!k_Name.empty())
        {
            const auto k_Pk = std::pair{*k_Git, "pkg:" + k_Name};
            if (pins.contains(k_Pk))
            {
                dupPkgKeys.insert(k_Pk);
            }
            else
            {
                pins.emplace(k_Pk, k_Pin);
            }
        }
    }
    for (const auto& pk : dupPkgKeys)
    {
        pins.erase(pk);
    }
    return pins;
}

} // namespace Agni::Project::Internal
