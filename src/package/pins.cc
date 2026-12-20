#include "package/pins.h"

#include "project.hpp"
#include "git_source.hpp"
#include "registry_source.hpp"
#include "toml_include.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "package/graph_checks.h"
#include "package/lock_format.h"
#include "package/paths.h"
#include <filesystem>

namespace crux::project::internal {

std::map<std::pair<std::string, std::string>, GitKeepPin> ExtractLockPins(
    const toml::table& lock_data, const fs::path& scope_root, const fs::path& scope_logical_root,
    const fs::path& root, const std::string& exclude_alias,
    std::string* excluded_rev_out,
    std::map<std::pair<std::string, std::string>, RegistryKeepPin>* reg_pins_out) {
    std::map<std::pair<std::string, std::string>, GitKeepPin> pins;
    if (reg_pins_out) {
        reg_pins_out->clear();
    }
    const auto* rows = lock_data["packages"].as_array();
    if (!rows) {
        return pins;
    }
    std::optional<std::pair<std::string, std::string>> excluded_source;
    std::optional<std::pair<std::string, std::string>> excluded_reg_source;
    std::map<std::string, const toml::table*> by_id;
    for (const auto& node : *rows) {
        if (const auto* row = node.as_table()) {
            if (const auto id = (*row)["id"].value<std::string>()) {
                by_id.emplace(*id, row);
            }
        }
    }
    if (!exclude_alias.empty()) {
        const auto root_rel = PortablePath(NormalizeLogical(root), scope_logical_root);
        for (const auto& node : *rows) {
            const auto* row = node.as_table();
            if (!row ||
                (*row)["source"].value<std::string>() != std::optional<std::string>("path")) {
                continue;
            }
            const auto p = (*row)["path"].value<std::string>();
            if (!p || (*p != root_rel && !(root == scope_root && *p == "."))) {
                continue;
            }
            if (const auto* deps = (*row)["dependencies"].as_table()) {
                if (const auto target_id = (*deps)[exclude_alias].value<std::string>()) {
                    if (auto it = by_id.find(*target_id); it != by_id.end()) {
                        const auto src = (*it->second)["source"].value<std::string>().value_or("");
                        if (src == "registry") {
                            const auto reg = (*it->second)["registry"].value<std::string>();
                            const auto nm = (*it->second)["name"].value<std::string>();
                            if (reg && nm) {
                                excluded_reg_source = std::pair{*reg, *nm};
                            }
                        } else {
                            const auto g = (*it->second)["git"].value<std::string>();
                            const auto r = (*it->second)["rev"].value<std::string>();
                            const auto s =
                                (*it->second)["subdir"].value<std::string>().value_or("");
                            if (g && r) {
                                excluded_source = std::pair{*g, s};
                                if (excluded_rev_out) {
                                    *excluded_rev_out = *r;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    std::set<std::pair<std::string, std::string>> dup_pkg_keys;
    for (const auto& node : *rows) {
        const auto* row = node.as_table();
        if (!row) {
            continue;
        }
        const auto src = (*row)["source"].value<std::string>().value_or("");
        if (src == "registry" && reg_pins_out) {
            const auto reg = (*row)["registry"].value<std::string>();
            const auto name = (*row)["name"].value<std::string>();
            const auto ver = (*row)["version"].value<std::string>();
            const auto sha = (*row)["archive_sha256"].value<std::string>();
            const auto sum = (*row)["checksum"].value<std::string>();
            if (reg && name && ver && sha && sum && valid_registry_url(*reg) &&
                valid_registry_package_name(*name) && parse_semver(*ver) &&
                ValidLockChecksum(*sha) && ValidLockChecksum(*sum)) {
                const auto rkey = std::pair{*reg, *name};
                if (!excluded_reg_source || *excluded_reg_source != rkey) {
                    reg_pins_out->emplace(rkey, RegistryKeepPin{*ver, *sha, *sum});
                }
            }
            continue;
        }
        if (src != "git") {
            continue;
        }
        const auto git = (*row)["git"].value<std::string>();
        const auto rev = (*row)["rev"].value<std::string>();
        const auto name = (*row)["name"].value<std::string>().value_or("");
        const auto subdir = (*row)["subdir"].value<std::string>().value_or("");
        if (!git || !rev || !valid_git_url(*git) || !valid_git_rev(*rev) ||
            (!subdir.empty() && !LockedSubdir(subdir))) {
            continue;
        }
        if (excluded_source && *excluded_source == std::pair{*git, subdir}) {
            continue;
        }
        std::vector<std::string> tags;
        std::vector<std::string> branches;
        try {
            tags = ReadLockGitRefs(*row, "tag", "tags", "invalid locked git tag");
            branches = ReadLockGitRefs(*row, "branch", "branches", "invalid locked git branch");
        } catch (const Error&) {
            continue;
        }
        GitKeepPin pin{*rev, name, std::move(tags), std::move(branches)};
        pins[{*git, subdir.empty() ? std::string{} : "subdir:" + subdir}] = pin;
        if (!name.empty()) {
            const auto pk = std::pair{*git, "pkg:" + name};
            if (pins.contains(pk)) {
                dup_pkg_keys.insert(pk);
            } else {
                pins.emplace(pk, pin);
            }
        }
    }
    for (const auto& pk : dup_pkg_keys) {
        pins.erase(pk);
    }
    return pins;
}


} // namespace crux::project::internal
