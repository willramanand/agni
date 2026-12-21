#include "package/GraphChecks.hpp"

#include <algorithm>
#include <expected>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "git_source.hpp"
#include "package/Diagnostic.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

// Depth-first with an explicit stack (no native recursion), so a dependency
// chain may be as long as the graph.
auto ValidateCycle(const Graph& graph) -> std::expected<void, Error>
{
    std::set<std::string> active;
    std::set<std::string> complete;
    struct Frame
    {
        std::string m_Id;
        std::map<std::string, std::string>::const_iterator m_Next;
    };
    std::vector<Frame> chain;
    const auto k_Enter = [&](const std::string& id) -> std::expected<void, Error>
    {
        if (complete.contains(id))
        {
            return {};
        }
        const auto& package = graph.m_Packages.at(id);
        if (active.contains(id))
        {
            std::string paths;
            for (const auto& frame : chain)
            {
                paths += graph.m_Packages.at(frame.m_Id).m_Root.string() + " -> ";
            }
            return PackageError("PKG0005", "dependency cycle: " + paths + package.m_Root.string());
        }
        active.insert(id);
        chain.push_back({id, package.m_Dependencies.begin()});
        return {};
    };
    // D-B20: a workspace graph is walked from every member.
    for (const auto& start : graph.m_Members.empty() ? std::vector<std::string>{graph.m_Entry} : graph.m_Members)
    {
        if (!complete.contains(start))
        {
            if (auto ok = k_Enter(start); !ok)
            {
                return ok;
            }
        }
        while (!chain.empty())
        {
            auto& frame = chain.back();
            const auto& package = graph.m_Packages.at(frame.m_Id);
            if (frame.m_Next == package.m_Dependencies.end())
            {
                active.erase(frame.m_Id);
                complete.insert(frame.m_Id);
                chain.pop_back();
                continue;
            }
            const auto k_Target = (frame.m_Next++)->second;
            if (!graph.m_Packages.contains(k_Target))
            {
                return PackageError("PKG0001", "lock refers to an unavailable package identity: " + k_Target);
            }
            if (auto ok = k_Enter(k_Target); !ok)
            { // may invalidate `frame`; the loop re-reads it
                return ok;
            }
        }
    }
    if (complete.size() != graph.m_Packages.size())
    {
        return PackageError("PKG0001", "lock contains packages unreachable from its root");
    }
    return {};
}

} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{
namespace
{

void InsertUniqueSorted(std::vector<std::string>& items, const std::string& value)
{
    if (value.empty())
    {
        return;
    }
    const auto k_Pos = std::lower_bound(items.begin(), items.end(), value);
    if (k_Pos == items.end() || *k_Pos != value)
    {
        items.insert(k_Pos, value);
    }
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto ReadLockGitRefs(const toml::table& row, const char* singleKey, const char* multiKey, const char* failMessage)
    -> std::expected<std::vector<std::string>, Error>
{
    std::vector<std::string> out;
    const bool k_HasSingle = row.contains(singleKey);
    const bool k_HasMulti = row.contains(multiKey);
    if (k_HasSingle && k_HasMulti)
    {
        return PackageError("PKG0007", failMessage);
    }
    if (k_HasSingle)
    {
        const auto* text = row[singleKey].as_string();
        if (!text || !valid_git_ref(text->get()))
        {
            return PackageError("PKG0007", failMessage);
        }
        out.push_back(text->get());
    }
    else if (k_HasMulti)
    {
        const auto* list = row[multiKey].as_array();
        if (!list || list->empty() || list->size() > 1024)
        {
            return PackageError("PKG0007", failMessage);
        }
        for (const auto& item : *list)
        {
            const auto* text = item.as_string();
            if (!text || !valid_git_ref(text->get()))
            {
                return PackageError("PKG0007", failMessage);
            }
            InsertUniqueSorted(out, text->get());
        }
        if (out.size() != list->size())
        {
            return PackageError("PKG0007", failMessage);
        }
    }
    return out;
}

void PopulateGitPackageSelectors(Graph& graph)
{
    for (auto& [k_Unused, pkg] : graph.m_Packages)
    {
        (void)k_Unused;
        pkg.m_GitTags.clear();
        pkg.m_GitBranches.clear();
    }
    for (const auto& [k_Unused, k_Pkg] : graph.m_Packages)
    {
        (void)k_Unused;
        for (const auto& [k_Alias, k_Dep] : k_Pkg.m_Requirements)
        {
            if (k_Dep.m_Git.empty())
            {
                continue;
            }
            auto& target = graph.m_Packages.at(k_Pkg.m_Dependencies.at(k_Alias));
            InsertUniqueSorted(target.m_GitTags, k_Dep.m_GitTag);
            if (!k_Dep.m_Version.empty())
            {
                InsertUniqueSorted(target.m_GitTags, k_Dep.m_ResolvedTag);
            }
            InsertUniqueSorted(target.m_GitBranches, k_Dep.m_GitBranch);
        }
    }
}

} // namespace Agni::Project::Internal
