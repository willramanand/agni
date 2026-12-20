#include "package/resolve_fresh.h"

#include "project.hpp"
#include "git_source.hpp"
#include "package/manifest_section.h"
#include "registry_source.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <tuple>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "package/dependency_choice.h"
#include "package/diagnostic.h"
#include "package/graph_checks.h"
#include "package/manifest.h"
#include "package/paths.h"
#include "package/pins.h"
#include <filesystem>

namespace crux::project::internal {
namespace {

struct GitRepoCache {
    explicit GitRepoCache(GitFetch fetch) : git_fetch(fetch) {}
    const GitFetch git_fetch;
    std::map<std::pair<std::string, std::string>, std::string> tags;
    std::map<std::pair<std::string, std::string>, std::string> branches;
    std::map<std::string, std::vector<GitTagRef>> tag_lists;
    std::map<std::pair<std::string, std::string>, std::string> short_revs;
    const std::string& resolve_tag(const std::string& url, const std::string& tag) {
        const auto key = std::pair{url, tag};
        if (auto it = tags.find(key); it != tags.end()) {
            return it->second;
        }
        return tags.emplace(key, git_resolve_tag(url, tag, git_fetch)).first->second;
    }
    const std::string& resolve_branch(const std::string& url, const std::string& branch) {
        const auto key = std::pair{url, branch};
        if (auto it = branches.find(key); it != branches.end()) {
            return it->second;
        }
        return branches.emplace(key, git_resolve_branch(url, branch, git_fetch)).first->second;
    }
    const std::vector<GitTagRef>& list_tags(const std::string& url) {
        if (auto it = tag_lists.find(url); it != tag_lists.end()) {
            return it->second;
        }
        return tag_lists.emplace(url, git_list_tags(url, git_fetch)).first->second;
    }
    const std::string& resolve_short_rev(const std::string& url, const std::string& rev_spec) {
        const auto key = std::pair{url, rev_spec};
        if (auto it = short_revs.find(key); it != short_revs.end()) {
            return it->second;
        }
        return short_revs.emplace(key, git_resolve_short_rev(url, rev_spec, git_fetch))
            .first->second;
    }
};


std::string DescribeGitConstraint(const GitDepSpec& spec) {
    if (!spec.rev.empty()) {
        return "rev '" + spec.rev + "'";
    }
    if (!spec.tag.empty()) {
        return "tag '" + spec.tag + "'";
    }
    if (!spec.branch.empty()) {
        return "branch '" + spec.branch + "'";
    }
    return "version '" + spec.version + "'";
}


} // namespace
} // namespace crux::project::internal

namespace crux::project::internal {

// `entries` (D-B20 workspaces): the member roots, walked in order into one graph (default: just
// `root`); `replaced` is the package whose manifest `replacement` stands for (default `root`).
Graph ResolveFreshGraph(
    GitFetch git_fetch, const fs::path& root, const toml::table* replacement,
    const std::vector<fs::path>& entries, const fs::path& replaced,
    const fs::path& logical_root, const std::vector<fs::path>& logical_entries,
    const std::map<std::pair<std::string, std::string>, GitKeepPin>* kept_pins,
    const std::map<std::pair<std::string, std::string>, RegistryKeepPin>* kept_reg_pins) {
    struct RecordedConstraint {
        fs::path requirer_root;
        std::string requirer;
        std::string alias;
        GitDepSpec spec;
        bool operator==(const RecordedConstraint& other) const {
            return requirer_root == other.requirer_root && requirer == other.requirer &&
                   alias == other.alias && spec.url == other.spec.url &&
                   spec.rev == other.spec.rev && spec.tag == other.spec.tag &&
                   spec.branch == other.spec.branch && spec.version == other.spec.version &&
                   spec.subdir == other.spec.subdir && spec.package == other.spec.package;
        }
    };
    struct GroupState {
        std::vector<RecordedConstraint> constraints;
        std::string chosen_rev;
        std::string chosen_tag;
        std::optional<GitKeepPin> kept_pin;
    };
    struct RegConstraint {
        fs::path requirer_root;
        std::string requirer;
        std::string alias;
        RegistryDepSpec spec;
        bool operator==(const RegConstraint& other) const {
            return requirer_root == other.requirer_root && requirer == other.requirer &&
                   alias == other.alias && spec.registry == other.spec.registry &&
                   spec.package == other.spec.package && spec.version == other.spec.version;
        }
    };
    struct RegGroupState {
        RegistryConfig cfg;
        std::vector<RegConstraint> constraints;
        std::string chosen_version;
        std::string chosen_archive_sha256;
        std::string chosen_tree_blake3;
        std::optional<RegistryKeepPin> kept_pin;
    };
    std::map<std::pair<std::string, std::string>, std::vector<RegistryIndexVersion>>
        reg_index_cache;
    std::map<std::pair<std::string, std::string>, RegGroupState> reg_groups;
    const auto list_reg_versions =
        [&](const RegistryConfig& cfg,
            const std::string& pkg_name) -> const std::vector<RegistryIndexVersion>& {
        const auto key = std::pair{cfg.canonical_url, pkg_name};
        if (auto it = reg_index_cache.find(key); it != reg_index_cache.end()) {
            return it->second;
        }
        return reg_index_cache
            .emplace(key, fetch_sparse_index(cfg, pkg_name, git_fetch != GitFetch::allowed))
            .first->second;
    };
    const auto try_kept_reg_pin = [](RegGroupState& rg) -> bool {
        if (!rg.kept_pin) {
            return false;
        }
        const auto sv = parse_semver(rg.kept_pin->version);
        if (!sv) {
            rg.kept_pin.reset();
            return false;
        }
        for (const auto& c : rg.constraints) {
            if (!semver_req_matches(*sv, c.spec.version)) {
                rg.kept_pin.reset();
                return false;
            }
        }
        rg.chosen_version = rg.kept_pin->version;
        rg.chosen_archive_sha256 = rg.kept_pin->archive_sha256;
        rg.chosen_tree_blake3 = rg.kept_pin->checksum;
        return true;
    };
    const auto resolve_reg_group = [&](const std::string& pkg_name, RegGroupState& rg) {
        const auto& versions = list_reg_versions(rg.cfg, pkg_name);
        const RegistryIndexVersion* best = nullptr;
        std::optional<SemVer> best_sv;
        for (const auto& v : versions) {
            if (v.yanked) {
                continue;
            }
            const auto sv = parse_semver(v.vers);
            if (!sv) {
                continue;
            }
            bool ok = true;
            for (const auto& c : rg.constraints) {
                if (!semver_req_matches(*sv, c.spec.version)) {
                    ok = false;
                    break;
                }
            }
            if (ok && (!best_sv || *sv > *best_sv)) {
                best = &v;
                best_sv = *sv;
            }
        }
        if (!best) {
            if (rg.constraints.size() == 1) {
                FailPackage("PKG0002", "no version of registry package '" + pkg_name + "' matches '" +
                                    rg.constraints[0].spec.version + "' (requested by '" +
                                    rg.constraints[0].requirer + "')");
            }
            for (size_t i = 1; i < rg.constraints.size(); ++i) {
                for (size_t j = 0; j < i; ++j) {
                    const bool pair_ok =
                        std::any_of(versions.begin(), versions.end(), [&](const auto& v) {
                            if (v.yanked) {
                                return false;
                            }
                            const auto sv = parse_semver(v.vers);
                            return sv && semver_req_matches(*sv, rg.constraints[j].spec.version) &&
                                   semver_req_matches(*sv, rg.constraints[i].spec.version);
                        });
                    if (!pair_ok) {
                        FailPackage("PKG0001", "conflicting version requirements for registry package '" +
                                            pkg_name + "': package '" + rg.constraints[j].requirer +
                                            "' (version '" + rg.constraints[j].spec.version +
                                            "') and package '" + rg.constraints[i].requirer +
                                            "' (version '" + rg.constraints[i].spec.version + "')");
                    }
                }
            }
            FailPackage("PKG0001",
                 "conflicting version requirements for registry package '" + pkg_name + "'");
        }
        rg.chosen_version = best->vers;
        rg.chosen_archive_sha256 = best->cksum;
        rg.chosen_tree_blake3 = best->tree_blake3;
    };
    GitRepoCache repo_cache(git_fetch);
    std::map<std::pair<std::string, std::string>, GroupState> groups;
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> unified_keys;
    const auto canonical_key = [&](const std::string& url, const std::string& target) {
        std::pair<std::string, std::string> cur{url, target};
        for (auto it = unified_keys.find(cur); it != unified_keys.end() && it->second != cur;
             it = unified_keys.find(cur)) {
            cur = it->second;
        }
        return cur;
    };
    const auto raw_key_of = [](const GitDepSpec& spec) -> std::pair<std::string, std::string> {
        if (!spec.subdir.empty()) {
            return {spec.url, "subdir:" + spec.subdir};
        }
        if (!spec.package.empty()) {
            return {spec.url, "pkg:" + spec.package};
        }
        return {spec.url, ""};
    };
    const auto resolve_group = [&](const std::string& url, GroupState& group) {
        const RecordedConstraint* pinned_by = nullptr;
        std::string fixed_rev;
        std::string fixed_tag;
        for (const auto& c : group.constraints) {
            if (!c.spec.version.empty()) {
                continue;
            }
            std::string rev;
            std::string tag;
            if (!c.spec.rev.empty()) {
                rev = repo_cache.resolve_short_rev(url, c.spec.rev);
            } else if (!c.spec.tag.empty()) {
                rev = repo_cache.resolve_tag(url, c.spec.tag);
                tag = c.spec.tag;
            } else {
                rev = repo_cache.resolve_branch(url, c.spec.branch);
            }
            if (!pinned_by) {
                pinned_by = &c;
                fixed_rev = rev;
                fixed_tag = tag;
            } else if (rev != fixed_rev) {
                std::string msg = "conflicting git dependency for ";
                msg += url;
                msg += ": package '";
                msg += pinned_by->requirer;
                msg += "' (requires ";
                msg += DescribeGitConstraint(pinned_by->spec);
                msg += ") and package '";
                msg += c.requirer;
                msg += "' (requires ";
                msg += DescribeGitConstraint(c.spec);
                msg += ") resolve to different commits (";
                msg += fixed_rev;
                msg += " vs ";
                msg += rev;
                msg += ')';
                FailPackage("PKG0001", msg);
            } else if (fixed_tag.empty() && !tag.empty()) {
                fixed_tag = tag;
            }
        }
        if (pinned_by) {
            std::vector<std::string> version_reqs;
            std::string pkg_name;
            std::string subdir_name;
            for (const auto& c : group.constraints) {
                if (pkg_name.empty() && !c.spec.package.empty()) {
                    pkg_name = c.spec.package;
                }
                if (subdir_name.empty() && !c.spec.subdir.empty()) {
                    subdir_name = std::string(git_subdir_basename(c.spec.subdir));
                }
                if (!c.spec.version.empty()) {
                    version_reqs.push_back(c.spec.version);
                }
            }
            std::string version_tag;
            if (!version_reqs.empty()) {
                const auto& tags = repo_cache.list_tags(url);
                std::string effective_pkg = pkg_name;
                bool use_pkg_only = !pkg_name.empty() && has_package_semver_tags(tags, pkg_name);
                if (pkg_name.empty() && !subdir_name.empty()) {
                    const bool sub_match =
                        (!fixed_tag.empty() &&
                         tag_matches_semver_reqs(fixed_tag, version_reqs, subdir_name, true)) ||
                        std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
                            return tag_matches_semver_reqs(item.tag, version_reqs, subdir_name,
                                                           true);
                        });
                    if (sub_match) {
                        effective_pkg = subdir_name;
                        use_pkg_only = true;
                    }
                }
                if (!fixed_tag.empty() &&
                    tag_matches_semver_reqs(fixed_tag, version_reqs, effective_pkg, use_pkg_only)) {
                    version_tag = fixed_tag;
                } else {
                    for (const auto& item : tags) {
                        if (item.rev == fixed_rev &&
                            tag_matches_semver_reqs(item.tag, version_reqs, effective_pkg,
                                                    use_pkg_only)) {
                            version_tag = item.tag;
                            break;
                        }
                    }
                    if (version_tag.empty()) {
                        const RecordedConstraint* bad = nullptr;
                        for (const auto& c : group.constraints) {
                            if (c.spec.version.empty()) {
                                continue;
                            }
                            const bool ok =
                                (!fixed_tag.empty() &&
                                 tag_matches_semver_reqs(fixed_tag, {c.spec.version}, effective_pkg,
                                                         use_pkg_only)) ||
                                std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
                                    return item.rev == fixed_rev &&
                                           tag_matches_semver_reqs(item.tag, {c.spec.version},
                                                                   effective_pkg, use_pkg_only);
                                });
                            if (!ok) {
                                bad = &c;
                                break;
                            }
                        }
                        if (!bad) {
                            for (const auto& c : group.constraints) {
                                if (!c.spec.version.empty()) {
                                    bad = &c;
                                    break;
                                }
                            }
                        }
                        FailPackage("PKG0001", "conflicting git dependency for " + url + ": package '" +
                                            pinned_by->requirer + "' (requires " +
                                            DescribeGitConstraint(pinned_by->spec) +
                                            ") and package '" + bad->requirer + "' (requires " +
                                            DescribeGitConstraint(bad->spec) +
                                            ") cannot resolve to a single commit");
                    }
                }
            }
            group.chosen_rev = fixed_rev;
            group.chosen_tag = version_tag;
            return;
        }
        // Only version constraints in this group.
        std::vector<std::string> reqs;
        std::string pkg_name;
        std::string subdir_hint;
        for (const auto& c : group.constraints) {
            reqs.push_back(c.spec.version);
            if (pkg_name.empty() && !c.spec.package.empty()) {
                pkg_name = c.spec.package;
            }
            if (subdir_hint.empty() && !c.spec.subdir.empty()) {
                subdir_hint = c.spec.subdir;
            }
        }
        const auto& tags = repo_cache.list_tags(url);
        const auto picked = select_semver_tag(tags, reqs, pkg_name, subdir_hint);
        if (!picked) {
            if (group.constraints.size() == 1) {
                FailPackage("PKG0002", "no tag in " + url + " matches version requirement '" + reqs[0] +
                                    "' (requested by package '" + group.constraints[0].requirer +
                                    "')");
            }
            for (size_t i = 1; i < group.constraints.size(); ++i) {
                std::vector<std::string> prefix(reqs.begin(),
                                                reqs.begin() + static_cast<std::ptrdiff_t>(i));
                if (select_semver_tag(tags, prefix, pkg_name, subdir_hint).has_value() &&
                    !select_semver_tag(
                         tags,
                         std::vector<std::string>(
                             reqs.begin(), reqs.begin() + static_cast<std::ptrdiff_t>(i + 1)),
                         pkg_name, subdir_hint)
                         .has_value()) {
                    size_t conflict_idx = 0;
                    for (size_t j = 0; j < i; ++j) {
                        if (!select_semver_tag(tags, {reqs[j], reqs[i]}, pkg_name, subdir_hint)
                                 .has_value()) {
                            conflict_idx = j;
                            break;
                        }
                    }
                    FailPackage("PKG0001",
                         "conflicting version requirements for git dependency " + url +
                             ": package '" + group.constraints[conflict_idx].requirer + "' (" +
                             DescribeGitConstraint(group.constraints[conflict_idx].spec) +
                             ") and package '" + group.constraints[i].requirer + "' (" +
                             DescribeGitConstraint(group.constraints[i].spec) + ")");
                }
            }
            FailPackage("PKG0001", "conflicting version requirements for git dependency " + url +
                                ": package '" + group.constraints.front().requirer + "' (" +
                                DescribeGitConstraint(group.constraints.front().spec) +
                                ") and package '" + group.constraints.back().requirer + "' (" +
                                DescribeGitConstraint(group.constraints.back().spec) + ")");
        }
        group.chosen_rev = picked->rev;
        group.chosen_tag = picked->tag;
    };
    const auto matches_kept_pin = [](const GitKeepPin& pin, const GitDepSpec& spec) {
        if (!spec.rev.empty()) {
            return pin.rev.starts_with(spec.rev);
        }
        if (!spec.tag.empty()) {
            return std::find(pin.tags.begin(), pin.tags.end(), spec.tag) != pin.tags.end();
        }
        if (!spec.branch.empty()) {
            return std::find(pin.branches.begin(), pin.branches.end(), spec.branch) !=
                   pin.branches.end();
        }
        if (!spec.package.empty()) {
            const bool pkg_only = has_package_semver_tags(pin.tags, spec.package);
            return std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
                return tag_matches_semver_reqs(t, {spec.version}, spec.package, pkg_only);
            });
        }
        const auto sub_base = git_subdir_basename(spec.subdir);
        if (!sub_base.empty() &&
            std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
                return tag_matches_semver_reqs(t, {spec.version}, sub_base, true);
            })) {
            return true;
        }
        return std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
            return tag_matches_semver_reqs(t, {spec.version}, pin.name, false);
        });
    };
    const auto try_kept_pin = [&](GroupState& group) -> bool {
        if (!group.kept_pin) {
            return false;
        }
        std::vector<std::string> version_reqs;
        std::string pkg_hint = group.kept_pin->name;
        std::string subdir_hint;
        bool has_pkg_selector = false;
        for (const auto& c : group.constraints) {
            if (!matches_kept_pin(*group.kept_pin, c.spec)) {
                group.kept_pin.reset();
                return false;
            }
            if (!c.spec.package.empty()) {
                pkg_hint = c.spec.package;
                has_pkg_selector = true;
            }
            if (subdir_hint.empty() && !c.spec.subdir.empty()) {
                subdir_hint = std::string(git_subdir_basename(c.spec.subdir));
            }
            if (!c.spec.version.empty()) {
                version_reqs.push_back(c.spec.version);
            }
        }
        std::string version_tag;
        if (!version_reqs.empty()) {
            const bool pkg_only = has_package_semver_tags(group.kept_pin->tags, pkg_hint);
            if (has_pkg_selector) {
                for (const auto& t : group.kept_pin->tags) {
                    if (tag_matches_semver_reqs(t, version_reqs, pkg_hint, pkg_only)) {
                        version_tag = t;
                        break;
                    }
                }
            } else {
                if (!subdir_hint.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, subdir_hint, true)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
                if (version_tag.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, "", false)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
                if (version_tag.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, pkg_hint, pkg_only)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
            }
            if (version_tag.empty()) {
                group.kept_pin.reset();
                return false;
            }
        }
        group.chosen_rev = group.kept_pin->rev;
        group.chosen_tag = version_tag;
        return true;
    };
    const auto prune_inactive_constraints =
        [&](const Graph& graph, const std::string& partial_parent_id,
            const Dependency* partial_edge, const fs::path& partial_child_root) {
            for (;;) {
                std::set<fs::path> active_roots;
                std::set<std::string> visited;
                std::vector<std::string> queue;
                if (!graph.members.empty()) {
                    for (const auto& m : graph.members) {
                        if (visited.insert(m).second) {
                            queue.push_back(m);
                        }
                    }
                } else if (!graph.entry.empty()) {
                    visited.insert(graph.entry);
                    queue.push_back(graph.entry);
                }
                const auto git_edge_active = [&](const Dependency& dep) {
                    if (dep.is_registry_source) {
                        const auto reg_it = reg_groups.find({dep.registry, dep.registry_package});
                        return reg_it != reg_groups.end() &&
                               dep.archive_sha256 == reg_it->second.chosen_archive_sha256;
                    }
                    if (!dep.is_git_source) {
                        return true;
                    }
                    const GitDepSpec spec{
                        dep.git,        dep.git_rev_spec,
                        dep.git_tag,    dep.git_branch,
                        dep.version,    dep.git_package.empty() ? dep.subdir : std::string{},
                        dep.git_package};
                    const auto raw = raw_key_of(spec);
                    const auto key = canonical_key(raw.first, raw.second);
                    const auto git_it = groups.find(key);
                    return git_it != groups.end() && dep.rev == git_it->second.chosen_rev &&
                           (dep.version.empty() || dep.resolved_tag == git_it->second.chosen_tag);
                };
                while (!queue.empty()) {
                    const auto pkg_id = std::move(queue.back());
                    queue.pop_back();
                    const auto& pkg = graph.packages.at(pkg_id);
                    active_roots.insert(pkg.root);
                    for (const auto& [alias, dep] : pkg.requirements) {
                        const auto dep_it = pkg.dependencies.find(alias);
                        if (dep_it == pkg.dependencies.end() || !git_edge_active(dep)) {
                            continue;
                        }
                        if (visited.insert(dep_it->second).second) {
                            queue.push_back(dep_it->second);
                        }
                    }
                }
                if (!partial_child_root.empty() &&
                    (partial_parent_id.empty() ||
                     (visited.contains(partial_parent_id) &&
                      (!partial_edge || git_edge_active(*partial_edge))))) {
                    active_roots.insert(partial_child_root);
                }
                bool changed_choice = false;
                for (auto it = groups.begin(); it != groups.end();) {
                    auto& group = it->second;
                    const size_t before = group.constraints.size();
                    group.constraints.erase(
                        std::remove_if(group.constraints.begin(), group.constraints.end(),
                                       [&](const RecordedConstraint& rc) {
                                           return !active_roots.contains(rc.requirer_root);
                                       }),
                        group.constraints.end());
                    if (group.constraints.size() == before) {
                        ++it;
                        continue;
                    }
                    if (group.constraints.empty()) {
                        it = groups.erase(it);
                        continue;
                    }
                    const std::string prev_rev = group.chosen_rev;
                    const std::string prev_tag = group.chosen_tag;
                    const std::string url = group.constraints.front().spec.url;
                    group.chosen_rev.clear();
                    group.chosen_tag.clear();
                    group.kept_pin.reset();
                    if (kept_pins) {
                        const auto raw = raw_key_of(group.constraints.front().spec);
                        auto pin = kept_pins->find(raw);
                        if (pin == kept_pins->end() && it->first != raw) {
                            pin = kept_pins->find(it->first);
                        }
                        if (pin != kept_pins->end()) {
                            group.kept_pin = pin->second;
                        }
                    }
                    if (!try_kept_pin(group)) {
                        resolve_group(url, group);
                    }
                    if (group.chosen_rev != prev_rev || group.chosen_tag != prev_tag) {
                        changed_choice = true;
                    }
                    ++it;
                }
                if (!changed_choice) {
                    for (auto rit = reg_groups.begin(); rit != reg_groups.end();) {
                        auto& rg = rit->second;
                        const size_t before = rg.constraints.size();
                        rg.constraints.erase(
                            std::remove_if(rg.constraints.begin(), rg.constraints.end(),
                                           [&](const RegConstraint& rc) {
                                               return !active_roots.contains(rc.requirer_root);
                                           }),
                            rg.constraints.end());
                        if (rg.constraints.size() == before) {
                            ++rit;
                            continue;
                        }
                        if (rg.constraints.empty()) {
                            rit = reg_groups.erase(rit);
                            continue;
                        }
                        const std::string prev_sha = rg.chosen_archive_sha256;
                        rg.chosen_version.clear();
                        rg.chosen_archive_sha256.clear();
                        rg.chosen_tree_blake3.clear();
                        rg.kept_pin.reset();
                        if (kept_reg_pins) {
                            if (const auto pin = kept_reg_pins->find(rit->first);
                                pin != kept_reg_pins->end()) {
                                rg.kept_pin = pin->second;
                            }
                        }
                        if (!try_kept_reg_pin(rg)) {
                            resolve_reg_group(rit->first.second, rg);
                        }
                        if (rg.chosen_archive_sha256 != prev_sha) {
                            changed_choice = true;
                        }
                        ++rit;
                    }
                }
                if (!changed_choice) {
                    break;
                }
            }
        };

    const auto& replaced_root = replaced.empty() ? root : replaced;
    const std::vector<fs::path> default_entries{root};
    const std::vector<fs::path> default_logical{
        logical_root.empty() ? NormalizeLogical(root) : NormalizeLogical(logical_root)};
    const auto& entry_roots = entries.empty() ? default_entries : entries;
    const auto& entry_logicals = entries.empty() ? default_logical : logical_entries;

    for (unsigned pass = 0; pass < 32; ++pass) {
        bool need_restart = false;
        Graph graph;
        graph.root = root;
        graph.logical_root =
            logical_root.empty() ? NormalizeLogical(root) : NormalizeLogical(logical_root);
        std::map<fs::path, std::string> loaded;
        fs::path current_requirer_root;
        std::string partial_parent_id;
        const Dependency* partial_edge = nullptr;
        fs::path partial_child_root;

        const GitResolverFn resolver =
            [&](const std::string& requirer_name, const std::string& alias,
                const GitDepSpec& spec) -> std::optional<GitResolvedChoice> {
            if (need_restart) {
                return std::nullopt;
            }
            const auto raw = raw_key_of(spec);
            const auto key = canonical_key(raw.first, raw.second);
            auto& group = groups[key];
            const RecordedConstraint rc{current_requirer_root, requirer_name, alias, spec};
            if (group.chosen_rev.empty()) {
                group.constraints.push_back(rc);
                if (kept_pins) {
                    auto pin = kept_pins->find(raw);
                    if (pin == kept_pins->end() && key != raw) {
                        pin = kept_pins->find(key);
                    }
                    if (pin != kept_pins->end()) {
                        group.kept_pin = pin->second;
                        if (try_kept_pin(group)) {
                            return GitResolvedChoice{group.chosen_rev,
                                                     {},
                                                     false,
                                                     spec.version.empty() ? std::string{}
                                                                          : group.chosen_tag};
                        }
                    }
                }
                group.kept_pin.reset();
                resolve_group(spec.url, group);
                return GitResolvedChoice{group.chosen_rev,
                                         {},
                                         false,
                                         spec.version.empty() ? std::string{} : group.chosen_tag};
            }
            if (std::find(group.constraints.begin(), group.constraints.end(), rc) ==
                group.constraints.end()) {
                group.constraints.push_back(rc);
                const std::string prev_rev = group.chosen_rev;
                const std::string prev_tag = group.chosen_tag;
                if (!try_kept_pin(group)) {
                    resolve_group(spec.url, group);
                }
                if (group.chosen_rev != prev_rev || group.chosen_tag != prev_tag) {
                    need_restart = true;
                    return std::nullopt;
                }
            }
            return GitResolvedChoice{group.chosen_rev,
                                     {},
                                     false,
                                     spec.version.empty() ? std::string{} : group.chosen_tag};
        };

        const RegistryResolverFn reg_resolver =
            [&](const std::string& requirer_name, const std::string& alias,
                const RegistryDepSpec& spec) -> std::optional<RegistryResolvedChoice> {
            if (need_restart) {
                return std::nullopt;
            }
            const auto key = std::pair{spec.registry, spec.package};
            auto& rg = reg_groups[key];
            if (rg.cfg.canonical_url.empty()) {
                rg.cfg =
                    resolve_registry_config(root, spec.registry, git_fetch == GitFetch::offline,
                                            git_fetch == GitFetch::allowed);
            }
            const RegConstraint rc{current_requirer_root, requirer_name, alias, spec};
            if (rg.chosen_archive_sha256.empty()) {
                rg.constraints.push_back(rc);
                if (kept_reg_pins) {
                    if (const auto pin = kept_reg_pins->find(key); pin != kept_reg_pins->end()) {
                        rg.kept_pin = pin->second;
                        if (try_kept_reg_pin(rg)) {
                            return RegistryResolvedChoice{rg.chosen_version,
                                                          rg.chosen_archive_sha256,
                                                          rg.chosen_tree_blake3, rg.cfg};
                        }
                    }
                }
                rg.kept_pin.reset();
                resolve_reg_group(spec.package, rg);
                return RegistryResolvedChoice{rg.chosen_version, rg.chosen_archive_sha256,
                                              rg.chosen_tree_blake3, rg.cfg};
            }
            if (std::find(rg.constraints.begin(), rg.constraints.end(), rc) ==
                rg.constraints.end()) {
                rg.constraints.push_back(rc);
                const std::string prev_sha = rg.chosen_archive_sha256;
                if (!try_kept_reg_pin(rg)) {
                    resolve_reg_group(spec.package, rg);
                }
                if (rg.chosen_archive_sha256 != prev_sha) {
                    need_restart = true;
                    return std::nullopt;
                }
            }
            return RegistryResolvedChoice{rg.chosen_version, rg.chosen_archive_sha256,
                                          rg.chosen_tree_blake3, rg.cfg};
        };

        auto load = [&](const fs::path& path,
                        const fs::path& pkg_logical) -> std::pair<std::string, bool> {
            const auto canonical = fs::canonical(path);
            if (loaded.contains(canonical)) {
                return {loaded.at(canonical), false};
            }
            const auto eff_logical =
                pkg_logical.empty() ? NormalizeLogical(canonical) : NormalizeLogical(pkg_logical);
            current_requirer_root = canonical;
            std::shared_ptr<const ProjectInputs> extension;
            auto package = ReadPackage(git_fetch, canonical, root, eff_logical, graph.logical_root,
                                      canonical == replaced_root ? replacement : nullptr, &resolver,
                                      true, &reg_resolver, &extension);
            if (need_restart) {
                partial_child_root = canonical;
                return {{}, false};
            }
            if (const auto* reg = registry_origin(canonical)) {
                if (package.name != reg->package || package.version != reg->version) {
                    FailPackage("PKG0007", "registry archive manifest identity mismatch: expected " +
                                        reg->package + " " + reg->version + ", found " +
                                        package.name + " " + package.version);
                }
            }
            const auto id = package.id;
            loaded[canonical] = id;
            if (!graph.packages.emplace(id, package).second) {
                FailPackage("PKG0001",
                     "distinct package sources produced a colliding identity; no aliasing is "
                     "permitted");
            }
            if (extension) {
                graph.project_inputs.emplace(id, std::move(extension));
            }
            return {id, true};
        };
        using Requirement = std::pair<const std::string, Dependency>;
        auto link = [&](const std::string& id, const Requirement& edge, const std::string& target) {
            const auto& [alias, requirement] = edge;
            if (requirement.is_registry_source) {
                const auto& rg =
                    reg_groups.at({requirement.registry, requirement.registry_package});
                const auto& target_pkg = graph.packages.at(target);
                if (target_pkg.name != requirement.registry_package ||
                    target_pkg.version != rg.chosen_version) {
                    FailPackage("PKG0007", "registry archive manifest identity mismatch: expected " +
                                        requirement.registry_package + " " + rg.chosen_version +
                                        ", found " + target_pkg.name + " " + target_pkg.version);
                }
            }
            if (requirement.git.empty() && !requirement.is_registry_source &&
                !requirement.version.empty() &&
                graph.packages.at(target).version != requirement.version) {
                FailPackage("PKG0006", "local dependency requires exact version " + requirement.version +
                                    ": " + requirement.path.string());
            }
            graph.packages.at(id).dependencies.emplace(alias, target);
        };
        struct Frame {
            std::string id;
            std::map<std::string, Dependency>::const_iterator next;
        };
        std::vector<Frame> stack;
        for (size_t i = 0; i < entry_roots.size(); ++i) {
            const auto& member = entry_roots[i];
            const auto member_logical =
                i < entry_logicals.size() ? entry_logicals[i] : NormalizeLogical(member);
            const auto [id, member_fresh] = load(member, member_logical);
            if (need_restart) {
                break;
            }
            if (!entries.empty()) {
                graph.members.push_back(id);
            }
            if (graph.entry.empty()) {
                graph.entry = id;
            }
            if (member_fresh) {
                stack.push_back({id, graph.packages.at(id).requirements.begin()});
            }
            while (!stack.empty()) {
                auto& frame = stack.back();
                if (frame.next == graph.packages.at(frame.id).requirements.end()) {
                    stack.pop_back();
                    continue;
                }
                const auto& edge = *frame.next++;
                const auto [target, fresh] = load(edge.second.path, edge.second.logical_path);
                if (need_restart) {
                    partial_parent_id = frame.id;
                    partial_edge = &edge.second;
                    break;
                }
                link(frame.id, edge, target);
                if (fresh) {
                    stack.push_back({target, graph.packages.at(target).requirements.begin()});
                }
            }
            if (need_restart) {
                break;
            }
        }
        if (need_restart) {
            prune_inactive_constraints(graph, partial_parent_id, partial_edge, partial_child_root);
            continue;
        }
        // Phase 1: unify distinct selector forms (e.g., `subdir = "packages/weft"` vs
        // `package = "weft"`) across all non-nested git edges sharing `(git, actual_subdir)`
        // before checking nested checkout path dependencies or final commit equality.
        const auto spec_of_dep = [](const Dependency& dep) {
            GitDepSpec spec{dep.git,        dep.git_rev_spec,
                            dep.git_tag,    dep.git_branch,
                            dep.version,    dep.git_package.empty() ? dep.subdir : std::string{},
                            dep.git_package};
            if (!dep.is_git_source) {
                spec.rev = dep.rev;
            }
            return spec;
        };
        struct NonNestedRef {
            std::pair<std::string, std::string> key;
            std::string rev;
            std::string resolved_tag;
        };
        std::map<std::pair<std::string, std::string>, NonNestedRef> non_nested_by_actual;
        for (const auto& [pkg_id, pkg] : graph.packages) {
            (void)pkg_id;
            for (const auto& [alias, dep] : pkg.requirements) {
                (void)alias;
                if (dep.git.empty() || !dep.is_git_source) {
                    continue;
                }
                const auto raw = raw_key_of(spec_of_dep(dep));
                const auto key = canonical_key(raw.first, raw.second);
                const auto actual = std::pair{dep.git, dep.subdir};
                auto it = non_nested_by_actual.find(actual);
                if (it == non_nested_by_actual.end()) {
                    non_nested_by_actual.emplace(actual,
                                                 NonNestedRef{key, dep.rev, dep.resolved_tag});
                    continue;
                }
                const auto target_key = canonical_key(it->second.key.first, it->second.key.second);
                if (target_key == key) {
                    continue;
                }
                auto& dst = groups[target_key];
                auto& src = groups[key];
                for (const auto& c : src.constraints) {
                    if (std::find(dst.constraints.begin(), dst.constraints.end(), c) ==
                        dst.constraints.end()) {
                        dst.constraints.push_back(c);
                    }
                }
                unified_keys[key] = target_key;
                groups.erase(key);
                const std::string prev_dst_tag = dst.chosen_tag;
                if (!try_kept_pin(dst)) {
                    resolve_group(dep.git, dst);
                }
                if (dst.chosen_rev != it->second.rev || dst.chosen_rev != dep.rev ||
                    dst.chosen_tag != prev_dst_tag ||
                    (!it->second.resolved_tag.empty() &&
                     dst.chosen_tag != it->second.resolved_tag) ||
                    (!dep.version.empty() && dep.resolved_tag != dst.chosen_tag)) {
                    need_restart = true;
                }
            }
        }
        if (!need_restart) {
            for (const auto& [pkg_id, pkg] : graph.packages) {
                (void)pkg_id;
                for (const auto& [alias, dep] : pkg.requirements) {
                    (void)alias;
                    if (dep.is_registry_source) {
                        const auto reg_it = reg_groups.find({dep.registry, dep.registry_package});
                        if (reg_it == reg_groups.end() ||
                            dep.archive_sha256 != reg_it->second.chosen_archive_sha256) {
                            need_restart = true;
                            break;
                        }
                        continue;
                    }
                    if (dep.git.empty() || !dep.is_git_source) {
                        continue;
                    }
                    const auto raw = raw_key_of(spec_of_dep(dep));
                    const auto key = canonical_key(raw.first, raw.second);
                    const auto group_it = groups.find(key);
                    if (group_it == groups.end() || dep.rev != group_it->second.chosen_rev ||
                        (!dep.version.empty() && dep.resolved_tag != group_it->second.chosen_tag)) {
                        need_restart = true;
                        break;
                    }
                }
                if (need_restart) {
                    break;
                }
            }
        }
        if (need_restart) {
            prune_inactive_constraints(graph, {}, nullptr, {});
            continue;
        }
        // Phase 2: all non-nested edges sharing `(git, actual_subdir)` have converged; reject any
        // conflicting commits across all git edges (including nested checkout path dependencies).
        struct EdgeRef {
            std::string rev;
            std::string requirer;
            std::string desc;
            bool is_nested_path = false;
            std::string nested_requirer;
            std::string nested_desc;
        };
        std::map<std::pair<std::string, std::string>, EdgeRef> by_actual;
        for (const auto& [pkg_id, pkg] : graph.packages) {
            (void)pkg_id;
            for (const auto& [alias, dep] : pkg.requirements) {
                (void)alias;
                if (dep.git.empty()) {
                    continue;
                }
                const bool is_nested_path = !dep.is_git_source;
                const std::string desc =
                    is_nested_path
                        ? ("path dependency inside git checkout at rev '" + dep.rev + "'")
                        : DescribeGitConstraint(spec_of_dep(dep));
                const auto actual = std::pair{dep.git, dep.subdir};
                auto it = by_actual.find(actual);
                if (it == by_actual.end()) {
                    by_actual.emplace(actual, EdgeRef{dep.rev, pkg.name, desc, is_nested_path,
                                                      is_nested_path ? pkg.name : std::string{},
                                                      is_nested_path ? desc : std::string{}});
                    continue;
                }
                if (dep.rev != it->second.rev) {
                    const std::string& other_req = !it->second.nested_requirer.empty()
                                                       ? it->second.nested_requirer
                                                       : it->second.requirer;
                    const std::string& other_desc =
                        !it->second.nested_desc.empty() ? it->second.nested_desc : it->second.desc;
                    std::string msg = "conflicting git dependency for ";
                    msg += dep.git;
                    msg += ": package '";
                    msg += other_req;
                    msg += "' (requires ";
                    msg += other_desc;
                    msg += ") and package '";
                    msg += pkg.name;
                    msg += "' (requires ";
                    msg += desc;
                    msg += ") resolve to different commits (";
                    msg += it->second.rev;
                    msg += " vs ";
                    msg += dep.rev;
                    msg += ')';
                    FailPackage("PKG0001", msg);
                }
                if (is_nested_path) {
                    if (it->second.nested_requirer.empty()) {
                        it->second.nested_requirer = pkg.name;
                        it->second.nested_desc = desc;
                    }
                } else if (it->second.is_nested_path) {
                    it->second.requirer = pkg.name;
                    it->second.desc = desc;
                    it->second.is_nested_path = false;
                }
            }
        }
        PopulateGitPackageSelectors(graph);
        ValidateCycle(graph);
        return graph;
    }
    FailPackage("PKG0001", "git dependency constraint resolution did not converge");
}


} // namespace crux::project::internal
