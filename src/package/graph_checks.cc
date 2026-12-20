#include "package/graph_checks.h"

#include "project.hpp"
#include "git_source.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <tuple>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "package/diagnostic.h"

namespace crux::project::internal {

// Depth-first with an explicit stack (no native recursion), so a dependency chain may be as long
// as the graph.
void ValidateCycle(const Graph& graph) {
    std::set<std::string> active, complete;
    struct Frame {
        std::string id;
        std::map<std::string, std::string>::const_iterator next;
    };
    std::vector<Frame> chain;
    auto enter = [&](const std::string& id) {
        if (complete.contains(id)) {
            return;
        }
        const auto& package = graph.packages.at(id);
        if (active.contains(id)) {
            std::string paths;
            for (const auto& frame : chain) {
                paths += graph.packages.at(frame.id).root.string() + " -> ";
            }
            FailPackage("PKG0005", "dependency cycle: " + paths + package.root.string());
        }
        active.insert(id);
        chain.push_back({id, package.dependencies.begin()});
    };
    // D-B20: a workspace graph is walked from every member.
    for (const auto& start :
         graph.members.empty() ? std::vector<std::string>{graph.entry} : graph.members) {
        if (!complete.contains(start)) {
            enter(start);
        }
        while (!chain.empty()) {
            auto& frame = chain.back();
            const auto& package = graph.packages.at(frame.id);
            if (frame.next == package.dependencies.end()) {
                active.erase(frame.id);
                complete.insert(frame.id);
                chain.pop_back();
                continue;
            }
            const auto target = (frame.next++)->second;
            if (!graph.packages.contains(target)) {
                FailPackage("PKG0001", "lock refers to an unavailable package identity: " + target);
            }
            enter(target); // may invalidate `frame`; the loop re-reads it
        }
    }
    if (complete.size() != graph.packages.size()) {
        FailPackage("PKG0001", "lock contains packages unreachable from its root");
    }
}


} // namespace crux::project::internal

namespace crux::project::internal {
namespace {

void InsertUniqueSorted(std::vector<std::string>& items, const std::string& value) {
    if (value.empty()) {
        return;
    }
    const auto pos = std::lower_bound(items.begin(), items.end(), value);
    if (pos == items.end() || *pos != value) {
        items.insert(pos, value);
    }
}


} // namespace
} // namespace crux::project::internal

namespace crux::project::internal {

std::vector<std::string> ReadLockGitRefs(const toml::table& row, const char* single_key,
                                            const char* multi_key, const char* fail_message) {
    std::vector<std::string> out;
    const bool has_single = row.contains(single_key);
    const bool has_multi = row.contains(multi_key);
    if (has_single && has_multi) {
        FailPackage("PKG0007", fail_message);
    }
    if (has_single) {
        const auto* text = row[single_key].as_string();
        if (!text || !valid_git_ref(text->get())) {
            FailPackage("PKG0007", fail_message);
        }
        out.push_back(text->get());
    } else if (has_multi) {
        const auto* list = row[multi_key].as_array();
        if (!list || list->empty() || list->size() > 1024) {
            FailPackage("PKG0007", fail_message);
        }
        for (const auto& item : *list) {
            const auto* text = item.as_string();
            if (!text || !valid_git_ref(text->get())) {
                FailPackage("PKG0007", fail_message);
            }
            InsertUniqueSorted(out, text->get());
        }
        if (out.size() != list->size()) {
            FailPackage("PKG0007", fail_message);
        }
    }
    return out;
}


void PopulateGitPackageSelectors(Graph& graph) {
    for (auto& [unused, pkg] : graph.packages) {
        (void)unused;
        pkg.git_tags.clear();
        pkg.git_branches.clear();
    }
    for (const auto& [unused, pkg] : graph.packages) {
        (void)unused;
        for (const auto& [alias, dep] : pkg.requirements) {
            if (dep.git.empty()) {
                continue;
            }
            auto& target = graph.packages.at(pkg.dependencies.at(alias));
            InsertUniqueSorted(target.git_tags, dep.git_tag);
            if (!dep.version.empty()) {
                InsertUniqueSorted(target.git_tags, dep.resolved_tag);
            }
            InsertUniqueSorted(target.git_branches, dep.git_branch);
        }
    }
}


} // namespace crux::project::internal
