#include "cli/TestImpact.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni::Cli
{

namespace Fs = std::filesystem;

namespace
{

constexpr std::string_view k_ImpactHeader = "agni-test-impact/1";
constexpr size_t k_ImpactMaxBytes = size_t{32} * size_t{1024} * size_t{1024};
constexpr size_t k_ImpactMaxItems = 500000;

void AppendLenField(std::string& out, std::string_view value)
{
    out += std::to_string(value.size());
    out += ':';
    out += value;
}

auto ParseU64(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return val;
}

struct WireCursor
{
    std::string_view m_Text;
    size_t m_Pos = 0;

    auto ReadLine() -> std::optional<std::string_view>
    {
        if (m_Pos >= m_Text.size())
        {
            return std::nullopt;
        }
        const size_t k_Nl = m_Text.find('\n', m_Pos);
        if (k_Nl == std::string_view::npos)
        {
            const std::string_view k_Tail = m_Text.substr(m_Pos);
            m_Pos = m_Text.size();
            return k_Tail;
        }
        std::string_view line = m_Text.substr(m_Pos, k_Nl - m_Pos);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        m_Pos = k_Nl + 1;
        return line;
    }

    auto ReadLenPrefixed(size_t maxLen = 65536) -> std::optional<std::string>
    {
        const size_t k_Colon = m_Text.find(':', m_Pos);
        if (k_Colon == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_Len = ParseU64(m_Text.substr(m_Pos, k_Colon - m_Pos));
        if (!k_Len || *k_Len > maxLen || k_Colon + 1 + *k_Len > m_Text.size())
        {
            return std::nullopt;
        }
        std::string out(m_Text.substr(k_Colon + 1, static_cast<size_t>(*k_Len)));
        m_Pos = k_Colon + 1 + static_cast<size_t>(*k_Len);
        return out;
    }

    auto ExpectChar(char c) -> bool
    {
        if (m_Pos >= m_Text.size() || m_Text[m_Pos] != c)
        {
            return false;
        }
        ++m_Pos;
        return true;
    }
};

auto Trim(std::string_view sv) -> std::string_view
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
    {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
    {
        sv.remove_suffix(1);
    }
    return sv;
}

auto StripComments(std::string_view src) -> std::string
{
    std::string out;
    out.reserve(src.size());
    bool inStr = false;
    bool escape = false;
    bool inLineComment = false;
    bool inBlockComment = false;
    for (size_t i = 0; i < src.size(); ++i)
    {
        const char k_C = src[i];
        const char k_Next = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (inLineComment)
        {
            if (k_C == '\n')
            {
                inLineComment = false;
                out.push_back('\n');
            }
            continue;
        }
        if (inBlockComment)
        {
            if (k_C == '*' && k_Next == '/')
            {
                inBlockComment = false;
                ++i;
            }
            else if (k_C == '\n')
            {
                out.push_back('\n');
            }
            continue;
        }
        if (inStr)
        {
            out.push_back(k_C);
            if (escape)
            {
                escape = false;
            }
            else if (k_C == '\\')
            {
                escape = true;
            }
            else if (k_C == '"')
            {
                inStr = false;
            }
            continue;
        }
        if (k_C == '"')
        {
            inStr = true;
            out.push_back(k_C);
            continue;
        }
        if (k_C == '/' && k_Next == '/')
        {
            inLineComment = true;
            ++i;
            continue;
        }
        if (k_C == '/' && k_Next == '*')
        {
            inBlockComment = true;
            ++i;
            continue;
        }
        out.push_back(k_C);
    }
    return out;
}

auto ParseImportPath(std::string_view line) -> std::optional<std::string>
{
    std::string_view s = Trim(line);
    if (s.starts_with("pub "))
    {
        s = Trim(s.substr(4));
    }
    if (!s.starts_with("import "))
    {
        return std::nullopt;
    }
    s = Trim(s.substr(7));
    if (s.empty())
    {
        return std::nullopt;
    }
    size_t end = 0;
    while (end < s.size() &&
           (std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '_' || s[end] == ':' || s[end] == '.'))
    {
        ++end;
    }
    if (end == 0)
    {
        return std::nullopt;
    }
    return std::string(s.substr(0, end));
}

auto ParseModuleName(std::string_view line) -> std::optional<std::string>
{
    std::string_view s = Trim(line);
    if (!s.starts_with("module "))
    {
        return std::nullopt;
    }
    s = Trim(s.substr(7));
    size_t end = 0;
    while (end < s.size() && (std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '_' || s[end] == ':'))
    {
        ++end;
    }
    if (end == 0)
    {
        return std::nullopt;
    }
    return std::string(s.substr(0, end));
}

auto ParseTestDeclName(std::string_view line) -> std::optional<std::string>
{
    std::string_view s = Trim(line);
    if (!s.starts_with("test "))
    {
        return std::nullopt;
    }
    s = Trim(s.substr(5));
    if (s.empty() || s.front() != '"')
    {
        return std::nullopt;
    }
    std::string name;
    bool escape = false;
    for (size_t i = 1; i < s.size(); ++i)
    {
        const char k_C = s[i];
        if (escape)
        {
            name.push_back(k_C);
            escape = false;
            continue;
        }
        if (k_C == '\\')
        {
            escape = true;
            continue;
        }
        if (k_C == '"')
        {
            return name;
        }
        name.push_back(k_C);
    }
    return std::nullopt;
}

void ExtractQuotedStrings(std::string_view text, std::vector<std::string>& out)
{
    bool inStr = false;
    bool escape = false;
    std::string cur;
    for (const char k_C : text)
    {
        if (!inStr)
        {
            if (k_C == '"')
            {
                inStr = true;
                cur.clear();
            }
            continue;
        }
        if (escape)
        {
            cur.push_back(k_C);
            escape = false;
            continue;
        }
        if (k_C == '\\')
        {
            escape = true;
            continue;
        }
        if (k_C == '"')
        {
            inStr = false;
            if (!cur.empty() && cur.size() <= 256)
            {
                out.push_back(cur);
            }
            continue;
        }
        cur.push_back(k_C);
    }
}

auto ResolveImportToFile(const std::string& importPath, const std::string& packageName,
                         const std::map<std::string, std::string>& moduleToFile,
                         const std::map<std::string, std::string>& snapshot) -> std::optional<std::string>
{
    if (importPath.starts_with("std::") || importPath == "std")
    {
        return std::nullopt;
    }
    std::string normalized = importPath;
    const std::string k_PkgPrefix = packageName + "::";
    if (!packageName.empty() && normalized.starts_with(k_PkgPrefix))
    {
        normalized = normalized.substr(k_PkgPrefix.size());
    }
    if (!packageName.empty() && normalized == packageName)
    {
        if (snapshot.contains("src/lib.agni"))
        {
            return std::string("src/lib.agni");
        }
        if (snapshot.contains("src/main.agni"))
        {
            return std::string("src/main.agni");
        }
    }

    // Try exact module name match, then progressively strip trailing symbol segment(s)
    // (e.g. `mapper::transform` -> `mapper`).
    std::string candidate = normalized;
    while (!candidate.empty())
    {
        if (const auto k_It = moduleToFile.find(candidate); k_It != moduleToFile.end())
        {
            return k_It->second;
        }
        std::string rel = "src/";
        for (size_t i = 0; i < candidate.size(); ++i)
        {
            if (i + 1 < candidate.size() && candidate[i] == ':' && candidate[i + 1] == ':')
            {
                rel.push_back('/');
                ++i;
            }
            else
            {
                rel.push_back(candidate[i]);
            }
        }
        if (snapshot.contains(rel + ".agni"))
        {
            return rel + ".agni";
        }
        if (snapshot.contains(rel + "/mod.agni"))
        {
            return rel + "/mod.agni";
        }
        const size_t k_Sep = candidate.rfind("::");
        if (k_Sep == std::string::npos)
        {
            break;
        }
        candidate = candidate.substr(0, k_Sep);
    }
    if (!packageName.empty() && importPath.starts_with(k_PkgPrefix))
    {
        if (snapshot.contains("src/lib.agni"))
        {
            return std::string("src/lib.agni");
        }
        if (snapshot.contains("src/main.agni"))
        {
            return std::string("src/main.agni");
        }
    }
    return std::nullopt;
}

void AddReasonUnique(std::map<std::string, std::vector<std::string>>& reasons, const std::string& id,
                     const std::string& reason)
{
    auto& list = reasons[id];
    if (std::ranges::find(list, reason) == list.end())
    {
        list.push_back(reason);
    }
}

} // namespace

auto IsGlobalImpactTrigger(const std::string& relPath) -> bool
{
    return relPath == "agni.toml" || relPath == "agni.lock" || relPath == "agni-access.toml" ||
           relPath == "__graph__" || relPath.starts_with("dep/");
}

auto SelectAffectedTests(const TestImpactRequest& request) -> TestImpactSelection
{
    const auto k_Started = std::chrono::steady_clock::now();
    TestImpactSelection out;
    out.m_ShardIndex = request.m_ShardIndex;
    out.m_ShardCount = request.m_ShardCount;

    const auto k_Finish = [&]() -> TestImpactSelection
    {
        out.m_ElapsedMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_Started).count();
        return out;
    };

    if (request.m_Current == nullptr)
    {
        out.m_FallbackFull = true;
        out.m_FallbackReason = "incomplete_graph";
        out.m_SelectionReason = "affected_fallback_incomplete_snapshot";
        out.m_ScopeStatus = "fallback_full";
        return k_Finish();
    }

    const TestImpactGraph& curr = *request.m_Current;
    out.m_TotalInventory = curr.m_TestRoots.size();

    std::vector<std::string> inventoryOrder;
    inventoryOrder.reserve(curr.m_TestRoots.size());
    std::unordered_map<std::string, const ImpactTestRoot*> currTestById;
    currTestById.reserve(curr.m_TestRoots.size());
    for (const auto& root : curr.m_TestRoots)
    {
        if (currTestById.emplace(root.m_Id, &root).second)
        {
            inventoryOrder.push_back(root.m_Id);
        }
    }

    const auto k_FinalizeSelection = [&](const std::set<std::string>& candidateSet)
    {
        std::vector<std::string> ordered;
        ordered.reserve(candidateSet.size());
        for (const auto& id : inventoryOrder)
        {
            if (candidateSet.contains(id))
            {
                ordered.push_back(id);
            }
        }
        if (request.m_ExplicitFilter.has_value())
        {
            std::vector<std::string> filtered;
            for (const auto& id : ordered)
            {
                if (request.m_ExplicitFilter->contains(id))
                {
                    filtered.push_back(id);
                }
                else
                {
                    out.m_OmittedDueToFilter.push_back(id);
                }
            }
            if (!out.m_OmittedDueToFilter.empty())
            {
                out.m_PartialDueToFilter = true;
                for (const auto& id : filtered)
                {
                    AddReasonUnique(out.m_Reasons, id, "partial_filter");
                }
            }
            ordered = std::move(filtered);
        }
        out.m_SelectedBeforeShard = ordered;
        if (request.m_ShardCount > 0 && request.m_ShardIndex >= 1 && request.m_ShardIndex <= request.m_ShardCount)
        {
            for (size_t i = 0; i < ordered.size(); ++i)
            {
                if ((i % request.m_ShardCount) == (request.m_ShardIndex - 1))
                {
                    out.m_Selected.push_back(ordered[i]);
                }
            }
        }
        else
        {
            out.m_Selected = std::move(ordered);
        }
    };

    const auto k_ReturnFull = [&](std::string fallbackReason, std::string selectionReason) -> TestImpactSelection
    {
        out.m_FallbackFull = true;
        out.m_FallbackReason = std::move(fallbackReason);
        out.m_SelectionReason = std::move(selectionReason);
        out.m_ScopeStatus = "fallback_full";
        const std::set<std::string> k_All(inventoryOrder.begin(), inventoryOrder.end());
        for (const auto& id : inventoryOrder)
        {
            AddReasonUnique(out.m_Reasons, id, out.m_FallbackReason);
        }
        k_FinalizeSelection(k_All);
        if (out.m_PartialDueToFilter)
        {
            out.m_ScopeStatus = "partial_filter";
        }
        return k_Finish();
    };

    if (request.m_Previous == nullptr || request.m_Previous->m_SchemaVersion != 1 ||
        request.m_Previous->m_ConfigKey != request.m_ExpectedConfigKey ||
        curr.m_ConfigKey != request.m_ExpectedConfigKey)
    {
        return k_ReturnFull("no_valid_baseline", "affected_fallback_no_baseline");
    }
    if (!curr.m_Complete || !request.m_Previous->m_Complete)
    {
        return k_ReturnFull("incomplete_graph", "affected_fallback_incomplete_snapshot");
    }

    const TestImpactGraph& prev = *request.m_Previous;

    // 1. Compute delta: added + removed + changed + renamed (old & new).
    // Deleted/removed nodes stay as tombstones in delta so reverse walk over
    // union(old_edges, new_edges) catches every consumer of deleted providers.
    std::set<std::string> deltaSet;
    for (const auto& [k_Node, k_Hash] : curr.m_NodeFingerprints)
    {
        const auto k_It = prev.m_NodeFingerprints.find(k_Node);
        if (k_It == prev.m_NodeFingerprints.end() || k_It->second != k_Hash)
        {
            deltaSet.insert(k_Node);
        }
    }
    for (const auto& [k_Node, k_Hash] : prev.m_NodeFingerprints)
    {
        if (!curr.m_NodeFingerprints.contains(k_Node))
        {
            deltaSet.insert(k_Node);
        }
    }
    out.m_DeltaNodes.assign(deltaSet.begin(), deltaSet.end());

    for (const auto& node : out.m_DeltaNodes)
    {
        if (IsGlobalImpactTrigger(node))
        {
            return k_ReturnFull("global_trigger:" + node, "affected_fallback_source_edit");
        }
    }

    // 2. Intern all node names into dense uint32_t IDs and build O(V + E) reverse
    //    adjacency over UNION of old + new edges (sub-10 ms for 10k nodes / 50k edges).
    std::vector<std::string_view> idToName;
    idToName.reserve(curr.m_NodeFingerprints.size() + prev.m_NodeFingerprints.size() + curr.m_TestRoots.size() + 32);
    std::unordered_map<std::string_view, uint32_t> nameToId;
    nameToId.reserve(idToName.capacity() * 2);

    const auto k_Intern = [&](std::string_view name) -> uint32_t
    {
        const auto [k_It, k_Inserted] = nameToId.emplace(name, static_cast<uint32_t>(idToName.size()));
        if (k_Inserted)
        {
            idToName.push_back(name);
        }
        return k_It->second;
    };

    struct RevEdge
    {
        uint32_t m_Consumer = 0;
        uint8_t m_IsFixture = 0;
    };
    // Pre-size adjacency buckets.
    for (const auto& d : out.m_DeltaNodes)
    {
        (void)k_Intern(d);
    }
    for (const auto& e : prev.m_Edges)
    {
        (void)k_Intern(e.m_Provider);
        (void)k_Intern(e.m_Consumer);
    }
    for (const auto& e : curr.m_Edges)
    {
        (void)k_Intern(e.m_Provider);
        (void)k_Intern(e.m_Consumer);
    }
    for (const auto& r : prev.m_TestRoots)
    {
        (void)k_Intern(r.m_SourceNode);
        (void)k_Intern(r.m_Id);
    }
    for (const auto& r : curr.m_TestRoots)
    {
        (void)k_Intern(r.m_SourceNode);
        (void)k_Intern(r.m_Id);
    }

    const size_t k_NodeCount = idToName.size();
    std::vector<std::vector<RevEdge>> revGraph(k_NodeCount);
    const auto k_AddRev = [&](const std::string& provider, const std::string& consumer, bool isFixture)
    {
        const uint32_t k_P = nameToId[provider];
        const uint32_t k_C = nameToId[consumer];
        revGraph[k_P].push_back({k_C, static_cast<uint8_t>(isFixture ? 1 : 0)});
    };
    for (const auto& e : prev.m_Edges)
    {
        k_AddRev(e.m_Provider, e.m_Consumer, e.m_Kind == "fixture");
    }
    for (const auto& e : curr.m_Edges)
    {
        k_AddRev(e.m_Provider, e.m_Consumer, e.m_Kind == "fixture");
    }
    for (const auto& r : prev.m_TestRoots)
    {
        k_AddRev(r.m_SourceNode, r.m_Id, false);
    }
    for (const auto& r : curr.m_TestRoots)
    {
        k_AddRev(r.m_SourceNode, r.m_Id, false);
    }

    // Soundness guard: if a tracked non-.agni workspace content file changed and has no
    // declared fixture consumers in either generation, we cannot prove no test reads it
    // dynamically -> fall back conservatively to full suite.
    for (const auto& d : out.m_DeltaNodes)
    {
        if (!d.ends_with(".agni") && d.find('.') != std::string::npos && !currTestById.contains(d))
        {
            const uint32_t k_Did = nameToId[d];
            if (revGraph[k_Did].empty())
            {
                return k_ReturnFull("unmapped_content:" + d, "affected_fallback_source_edit");
            }
        }
    }

    // 3. Cycle-safe dense BFS from delta over union reverse graph.
    constexpr uint32_t k_Unvisited = UINT32_MAX;
    constexpr uint32_t k_RootParent = UINT32_MAX - 1;
    std::vector<uint32_t> parent(k_NodeCount, k_Unvisited);
    std::vector<uint8_t> viaFixtureFlag(k_NodeCount, 0);
    std::vector<uint8_t> isUnknownDispatch(k_NodeCount, 0);
    for (const auto& u : curr.m_UnknownDispatchNodes)
    {
        if (const auto k_It = nameToId.find(u); k_It != nameToId.end())
        {
            isUnknownDispatch[k_It->second] = 1;
        }
    }
    for (const auto& u : prev.m_UnknownDispatchNodes)
    {
        if (const auto k_It = nameToId.find(u); k_It != nameToId.end())
        {
            isUnknownDispatch[k_It->second] = 1;
        }
    }

    std::vector<uint32_t> bfsQueue;
    bfsQueue.reserve(k_NodeCount);
    for (const auto& d : out.m_DeltaNodes)
    {
        const uint32_t k_Id = nameToId[d];
        if (parent[k_Id] == k_Unvisited)
        {
            parent[k_Id] = k_RootParent;
            bfsQueue.push_back(k_Id);
        }
    }

    bool hitUnknownDispatch = false;
    uint32_t unknownDispatchId = k_Unvisited;
    for (size_t head = 0; head < bfsQueue.size(); ++head)
    {
        const uint32_t k_Cur = bfsQueue[head];
        if (!hitUnknownDispatch && isUnknownDispatch[k_Cur] != 0)
        {
            hitUnknownDispatch = true;
            unknownDispatchId = k_Cur;
        }
        auto& edges = revGraph[k_Cur];
        if (edges.size() > 1)
        {
            std::sort(edges.begin(), edges.end(),
                      [&](const RevEdge& a, const RevEdge& b)
                      {
                          if (a.m_Consumer != b.m_Consumer)
                          {
                              return idToName[a.m_Consumer] < idToName[b.m_Consumer];
                          }
                          return a.m_IsFixture > b.m_IsFixture;
                      });
        }
        for (const auto& adj : edges)
        {
            if (parent[adj.m_Consumer] == k_Unvisited)
            {
                parent[adj.m_Consumer] = k_Cur;
                viaFixtureFlag[adj.m_Consumer] =
                    static_cast<uint8_t>((viaFixtureFlag[k_Cur] != 0 || adj.m_IsFixture != 0) ? 1 : 0);
                bfsQueue.push_back(adj.m_Consumer);
            }
        }
    }

    const auto k_ReconstructPath = [&](uint32_t targetId) -> std::vector<std::string>
    {
        std::vector<std::string> path;
        uint32_t cur = targetId;
        size_t steps = 0;
        while (cur != k_Unvisited && cur != k_RootParent && steps++ <= k_NodeCount)
        {
            path.emplace_back(idToName[cur]);
            cur = parent[cur];
        }
        std::ranges::reverse(path);
        return path;
    };

    // 4. Assemble candidate set: impacted test roots + new/changed tests + unresolved failures
    //    + mandatory smoke + untracked behavior + conservative unknown dispatch scope.
    std::unordered_set<std::string> prevTestIds;
    prevTestIds.reserve(prev.m_TestRoots.size());
    for (const auto& r : prev.m_TestRoots)
    {
        prevTestIds.insert(r.m_Id);
    }

    std::set<std::string> candidates;
    for (const auto& root : curr.m_TestRoots)
    {
        const uint32_t k_Rid = nameToId[root.m_Id];
        if (parent[k_Rid] != k_Unvisited)
        {
            candidates.insert(root.m_Id);
            out.m_ShortestPaths[root.m_Id] = k_ReconstructPath(k_Rid);
            AddReasonUnique(out.m_Reasons, root.m_Id,
                            viaFixtureFlag[k_Rid] != 0 ? "changed_fixture" : "runtime_dependency");
        }
        if (!prevTestIds.contains(root.m_Id))
        {
            candidates.insert(root.m_Id);
            AddReasonUnique(out.m_Reasons, root.m_Id, "new_test");
        }
        if (request.m_UnresolvedFailures.contains(root.m_Id))
        {
            candidates.insert(root.m_Id);
            AddReasonUnique(out.m_Reasons, root.m_Id, "prior_failure");
            out.m_UnresolvedFailuresIncluded.push_back(root.m_Id);
        }
        if (request.m_MandatorySmoke.contains(root.m_Id))
        {
            candidates.insert(root.m_Id);
            AddReasonUnique(out.m_Reasons, root.m_Id, "mandatory_smoke");
        }
        if (!out.m_DeltaNodes.empty() && root.m_UntrackedBehavior)
        {
            candidates.insert(root.m_Id);
            AddReasonUnique(out.m_Reasons, root.m_Id, "untracked_behavior");
        }
    }

    if (hitUnknownDispatch)
    {
        const auto k_UnknownPath = k_ReconstructPath(unknownDispatchId);
        for (const auto& root : curr.m_TestRoots)
        {
            candidates.insert(root.m_Id);
            AddReasonUnique(out.m_Reasons, root.m_Id, "unknown_dispatch");
            if (!out.m_ShortestPaths.contains(root.m_Id))
            {
                auto p = k_UnknownPath;
                p.push_back(root.m_Id);
                out.m_ShortestPaths[root.m_Id] = std::move(p);
            }
        }
    }

    // 5. Expand transitive prerequisites for selected candidates.
    std::deque<std::string> prereqQueue(candidates.begin(), candidates.end());
    while (!prereqQueue.empty())
    {
        const std::string k_Id = std::move(prereqQueue.front());
        prereqQueue.pop_front();
        const auto k_It = currTestById.find(k_Id);
        if (k_It == currTestById.end())
        {
            continue;
        }
        for (const auto& pre : k_It->second->m_Prerequisites)
        {
            if (currTestById.contains(pre) && candidates.insert(pre).second)
            {
                AddReasonUnique(out.m_Reasons, pre, "prerequisite_of:" + k_Id);
                prereqQueue.push_back(pre);
            }
        }
    }

    // Determine selection reason preserving existing public strings where applicable.
    if (out.m_DeltaNodes.empty() && candidates.empty())
    {
        out.m_SelectionReason = "affected_no_changes";
        out.m_ScopeStatus = "empty_no_changes";
    }
    else
    {
        bool onlyIntegration = !out.m_DeltaNodes.empty();
        for (const auto& d : out.m_DeltaNodes)
        {
            if (!(d.starts_with("tests/") && d.ends_with(".agni")))
            {
                onlyIntegration = false;
                break;
            }
        }
        if (onlyIntegration && !hitUnknownDispatch)
        {
            out.m_SelectionReason = "affected_integration_only";
        }
        else if (hitUnknownDispatch)
        {
            out.m_SelectionReason = "affected_unknown_dispatch";
        }
        else
        {
            out.m_SelectionReason = "affected_graph_selected";
        }
        out.m_ScopeStatus = "selected";
    }

    k_FinalizeSelection(candidates);
    if (out.m_PartialDueToFilter)
    {
        out.m_ScopeStatus = "partial_filter";
    }
    return k_Finish();
}

auto BuildPackageImpactGraph(const Fs::path& root, const std::string& configKey,
                             const std::map<std::string, std::string>& snapshot, const std::string& packageName)
    -> TestImpactGraph
{
    TestImpactGraph graph;
    graph.m_SchemaVersion = 1;
    graph.m_ConfigKey = configKey;
    graph.m_NodeFingerprints = snapshot;

    std::string genSeed;
    for (const auto& [k_K, k_V] : snapshot)
    {
        genSeed += k_K;
        genSeed += '=';
        genSeed += k_V;
        genSeed += '\n';
    }
    graph.m_Generation = HashHex(genSeed);

    // Pass 1: read all .agni files under src/ and tests/ and map module names -> rel path.
    struct ParsedSource
    {
        std::string m_RelPath;
        std::string m_CleanText;
        std::string m_ModuleName;
        std::vector<std::string> m_Imports;
        std::vector<std::string> m_Tests;
        bool m_IsIntegration = false;
        bool m_HasUnknownDispatch = false;
        bool m_HasUntrackedBehavior = false;
    };
    std::vector<ParsedSource> sources;
    std::map<std::string, std::string> moduleToFile;

    for (const auto& [k_Rel, k_Hash] : snapshot)
    {
        (void)k_Hash;
        if (!k_Rel.ends_with(".agni"))
        {
            continue;
        }
        if (!k_Rel.starts_with("src/") && !k_Rel.starts_with("tests/"))
        {
            continue;
        }
        const auto k_Text = TryReadWholeFile(root / Fs::path(k_Rel));
        if (!k_Text)
        {
            graph.m_Complete = false;
            continue;
        }
        ParsedSource ps;
        ps.m_RelPath = k_Rel;
        ps.m_IsIntegration = k_Rel.starts_with("tests/");
        ps.m_CleanText = StripComments(*k_Text);

        std::istringstream iss(ps.m_CleanText);
        for (std::string line; std::getline(iss, line);)
        {
            if (ps.m_ModuleName.empty())
            {
                if (const auto k_Mod = ParseModuleName(line))
                {
                    ps.m_ModuleName = *k_Mod;
                }
            }
            if (const auto k_Imp = ParseImportPath(line))
            {
                ps.m_Imports.push_back(*k_Imp);
                if (*k_Imp == "std::process" || k_Imp->starts_with("std::process::") || *k_Imp == "std::net" ||
                    k_Imp->starts_with("std::net::") || *k_Imp == "std::env" || k_Imp->starts_with("std::env::"))
                {
                    ps.m_HasUntrackedBehavior = true;
                }
            }
            if (!ps.m_IsIntegration)
            {
                if (const auto k_TestName = ParseTestDeclName(line))
                {
                    ps.m_Tests.push_back(*k_TestName);
                }
            }
        }
        if (ps.m_CleanText.find("extern \"C\"") != std::string::npos ||
            ps.m_CleanText.find("extern C ") != std::string::npos || ps.m_CleanText.find("dyn ") != std::string::npos)
        {
            ps.m_HasUnknownDispatch = true;
        }
        if (ps.m_ModuleName.empty() && !ps.m_IsIntegration)
        {
            // Fallback module name from stem.
            ps.m_ModuleName = Fs::path(k_Rel).stem().string();
        }
        if (!ps.m_IsIntegration && !ps.m_ModuleName.empty())
        {
            moduleToFile[ps.m_ModuleName] = k_Rel;
        }
        sources.push_back(std::move(ps));
    }

    // Pass 2: build deduplicated consumer -> provider edges + test roots.
    std::set<ImpactEdge> edgeSet;
    for (const auto& ps : sources)
    {
        if (ps.m_HasUnknownDispatch)
        {
            graph.m_UnknownDispatchNodes.insert(ps.m_RelPath);
        }
        for (const auto& imp : ps.m_Imports)
        {
            if (imp.starts_with("std::") || imp == "std")
            {
                continue;
            }
            if (const auto k_Target = ResolveImportToFile(imp, packageName, moduleToFile, snapshot))
            {
                if (*k_Target != ps.m_RelPath)
                {
                    edgeSet.insert({ps.m_RelPath, *k_Target, "import"});
                }
            }
            else if (!packageName.empty() && imp.starts_with(packageName + "::"))
            {
                // Unresolved local import -> mark graph incomplete so selection widens safely!
                graph.m_Complete = false;
            }
        }

        // Detect literal references to tracked non-Agni fixture files in the workspace.
        std::vector<std::string> literals;
        ExtractQuotedStrings(ps.m_CleanText, literals);
        for (const auto& lit : literals)
        {
            std::string norm = lit;
            std::ranges::replace(norm, '\\', '/');
            if (norm.starts_with("./"))
            {
                norm = norm.substr(2);
            }
            if (!norm.empty() && !norm.ends_with(".agni") && snapshot.contains(norm))
            {
                edgeSet.insert({ps.m_RelPath, norm, "fixture"});
            }
        }

        if (ps.m_IsIntegration)
        {
            ImpactTestRoot tr;
            tr.m_Id = "program::" + ps.m_RelPath;
            tr.m_SourceNode = ps.m_RelPath;
            tr.m_IsUnit = false;
            tr.m_ProgramRel = ps.m_RelPath;
            tr.m_UntrackedBehavior = ps.m_HasUntrackedBehavior;
            graph.m_TestRoots.push_back(std::move(tr));
        }
        else
        {
            for (const auto& testName : ps.m_Tests)
            {
                ImpactTestRoot tr;
                tr.m_Id = "unit::" + ps.m_ModuleName + "::" + testName;
                tr.m_SourceNode = ps.m_RelPath;
                tr.m_IsUnit = true;
                tr.m_UntrackedBehavior = ps.m_HasUntrackedBehavior;
                graph.m_TestRoots.push_back(std::move(tr));
            }
        }
    }

    graph.m_Edges.assign(edgeSet.begin(), edgeSet.end());
    return graph;
}

auto FormatTestImpactGraph(const TestImpactGraph& graph) -> std::string
{
    std::string out;
    out.reserve(4096);
    out += k_ImpactHeader;
    out += '\n';
    out += "cfg ";
    AppendLenField(out, graph.m_ConfigKey);
    out += '\n';
    out += "gen ";
    AppendLenField(out, graph.m_Generation);
    out += '\n';
    out += "complete ";
    out += graph.m_Complete ? '1' : '0';
    out += '\n';

    out += "nodes " + std::to_string(graph.m_NodeFingerprints.size()) + '\n';
    for (const auto& [k_Key, k_Hash] : graph.m_NodeFingerprints)
    {
        out += "n ";
        AppendLenField(out, k_Key);
        out += ' ';
        AppendLenField(out, k_Hash);
        out += '\n';
    }

    out += "edges " + std::to_string(graph.m_Edges.size()) + '\n';
    for (const auto& e : graph.m_Edges)
    {
        out += "e ";
        AppendLenField(out, e.m_Consumer);
        out += ' ';
        AppendLenField(out, e.m_Provider);
        out += ' ';
        AppendLenField(out, e.m_Kind);
        out += '\n';
    }

    out += "roots " + std::to_string(graph.m_TestRoots.size()) + '\n';
    for (const auto& r : graph.m_TestRoots)
    {
        out += "r ";
        AppendLenField(out, r.m_Id);
        out += ' ';
        AppendLenField(out, r.m_SourceNode);
        out += ' ';
        out += r.m_IsUnit ? '1' : '0';
        out += ' ';
        AppendLenField(out, r.m_ProgramRel);
        out += ' ';
        out += r.m_UntrackedBehavior ? '1' : '0';
        out += ' ';
        out += std::to_string(r.m_Prerequisites.size());
        for (const auto& pre : r.m_Prerequisites)
        {
            out += ' ';
            AppendLenField(out, pre);
        }
        out += '\n';
    }

    out += "unknowns " + std::to_string(graph.m_UnknownDispatchNodes.size()) + '\n';
    for (const auto& u : graph.m_UnknownDispatchNodes)
    {
        out += "u ";
        AppendLenField(out, u);
        out += '\n';
    }
    out += "end\n";
    return out;
}

auto ParseTestImpactGraph(const std::string& text) -> std::optional<TestImpactGraph>
{
    if (text.empty() || text.size() > k_ImpactMaxBytes)
    {
        return std::nullopt;
    }
    WireCursor cur{text, 0};
    const auto k_Hdr = cur.ReadLine();
    if (!k_Hdr || *k_Hdr != k_ImpactHeader)
    {
        return std::nullopt;
    }

    TestImpactGraph graph;
    graph.m_SchemaVersion = 1;

    if (cur.m_Text.substr(cur.m_Pos, 4) != "cfg ")
    {
        return std::nullopt;
    }
    cur.m_Pos += 4;
    const auto k_Cfg = cur.ReadLenPrefixed();
    if (!k_Cfg || !cur.ExpectChar('\n'))
    {
        return std::nullopt;
    }
    graph.m_ConfigKey = *k_Cfg;

    if (cur.m_Text.substr(cur.m_Pos, 4) != "gen ")
    {
        return std::nullopt;
    }
    cur.m_Pos += 4;
    const auto k_Gen = cur.ReadLenPrefixed();
    if (!k_Gen || !cur.ExpectChar('\n'))
    {
        return std::nullopt;
    }
    graph.m_Generation = *k_Gen;

    const auto k_CompLine = cur.ReadLine();
    if (!k_CompLine || (*k_CompLine != "complete 0" && *k_CompLine != "complete 1"))
    {
        return std::nullopt;
    }
    graph.m_Complete = (*k_CompLine == "complete 1");

    const auto k_NodesHdr = cur.ReadLine();
    if (!k_NodesHdr || !k_NodesHdr->starts_with("nodes "))
    {
        return std::nullopt;
    }
    const auto k_NodeCount = ParseU64(k_NodesHdr->substr(6));
    if (!k_NodeCount || *k_NodeCount > k_ImpactMaxItems)
    {
        return std::nullopt;
    }
    for (uint64_t i = 0; i < *k_NodeCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "n ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        auto key = cur.ReadLenPrefixed();
        if (!key || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto val = cur.ReadLenPrefixed();
        if (!val || !cur.ExpectChar('\n'))
        {
            return std::nullopt;
        }
        graph.m_NodeFingerprints.emplace(std::move(*key), std::move(*val));
    }

    const auto k_EdgesHdr = cur.ReadLine();
    if (!k_EdgesHdr || !k_EdgesHdr->starts_with("edges "))
    {
        return std::nullopt;
    }
    const auto k_EdgeCount = ParseU64(k_EdgesHdr->substr(6));
    if (!k_EdgeCount || *k_EdgeCount > k_ImpactMaxItems)
    {
        return std::nullopt;
    }
    graph.m_Edges.reserve(static_cast<size_t>(*k_EdgeCount));
    for (uint64_t i = 0; i < *k_EdgeCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "e ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        auto consumer = cur.ReadLenPrefixed();
        if (!consumer || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto provider = cur.ReadLenPrefixed();
        if (!provider || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto kind = cur.ReadLenPrefixed();
        if (!kind || !cur.ExpectChar('\n'))
        {
            return std::nullopt;
        }
        graph.m_Edges.push_back({std::move(*consumer), std::move(*provider), std::move(*kind)});
    }

    const auto k_RootsHdr = cur.ReadLine();
    if (!k_RootsHdr || !k_RootsHdr->starts_with("roots "))
    {
        return std::nullopt;
    }
    const auto k_RootCount = ParseU64(k_RootsHdr->substr(6));
    if (!k_RootCount || *k_RootCount > k_ImpactMaxItems)
    {
        return std::nullopt;
    }
    graph.m_TestRoots.reserve(static_cast<size_t>(*k_RootCount));
    for (uint64_t i = 0; i < *k_RootCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "r ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        ImpactTestRoot r;
        auto id = cur.ReadLenPrefixed();
        if (!id || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto src = cur.ReadLenPrefixed();
        if (!src || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        if (cur.m_Pos >= cur.m_Text.size() || (cur.m_Text[cur.m_Pos] != '0' && cur.m_Text[cur.m_Pos] != '1'))
        {
            return std::nullopt;
        }
        r.m_IsUnit = (cur.m_Text[cur.m_Pos++] == '1');
        if (!cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        auto progRel = cur.ReadLenPrefixed();
        if (!progRel || !cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        if (cur.m_Pos >= cur.m_Text.size() || (cur.m_Text[cur.m_Pos] != '0' && cur.m_Text[cur.m_Pos] != '1'))
        {
            return std::nullopt;
        }
        r.m_UntrackedBehavior = (cur.m_Text[cur.m_Pos++] == '1');
        if (!cur.ExpectChar(' '))
        {
            return std::nullopt;
        }
        size_t numEnd = cur.m_Pos;
        while (numEnd < cur.m_Text.size() && std::isdigit(static_cast<unsigned char>(cur.m_Text[numEnd])))
        {
            ++numEnd;
        }
        const auto k_PreCount = ParseU64(cur.m_Text.substr(cur.m_Pos, numEnd - cur.m_Pos));
        if (!k_PreCount || *k_PreCount > 4096)
        {
            return std::nullopt;
        }
        cur.m_Pos = numEnd;
        r.m_Prerequisites.reserve(static_cast<size_t>(*k_PreCount));
        for (uint64_t p = 0; p < *k_PreCount; ++p)
        {
            if (!cur.ExpectChar(' '))
            {
                return std::nullopt;
            }
            auto pre = cur.ReadLenPrefixed();
            if (!pre)
            {
                return std::nullopt;
            }
            r.m_Prerequisites.push_back(std::move(*pre));
        }
        if (!cur.ExpectChar('\n'))
        {
            return std::nullopt;
        }
        r.m_Id = std::move(*id);
        r.m_SourceNode = std::move(*src);
        r.m_ProgramRel = std::move(*progRel);
        graph.m_TestRoots.push_back(std::move(r));
    }

    const auto k_UnkHdr = cur.ReadLine();
    if (!k_UnkHdr || !k_UnkHdr->starts_with("unknowns "))
    {
        return std::nullopt;
    }
    const auto k_UnkCount = ParseU64(k_UnkHdr->substr(9));
    if (!k_UnkCount || *k_UnkCount > k_ImpactMaxItems)
    {
        return std::nullopt;
    }
    for (uint64_t i = 0; i < *k_UnkCount; ++i)
    {
        if (cur.m_Text.substr(cur.m_Pos, 2) != "u ")
        {
            return std::nullopt;
        }
        cur.m_Pos += 2;
        auto node = cur.ReadLenPrefixed();
        if (!node || !cur.ExpectChar('\n'))
        {
            return std::nullopt;
        }
        graph.m_UnknownDispatchNodes.insert(std::move(*node));
    }

    const auto k_End = cur.ReadLine();
    if (!k_End || *k_End != "end")
    {
        return std::nullopt;
    }
    return graph;
}

auto LoadTestImpactGraph(const Fs::path& path, const std::string& expectedConfigKey) -> std::optional<TestImpactGraph>
{
    const auto k_Read = ReadBounded(path, k_ImpactMaxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    auto parsed = ParseTestImpactGraph(k_Read.m_Text);
    if (!parsed || parsed->m_ConfigKey != expectedConfigKey)
    {
        return std::nullopt;
    }
    return parsed;
}

auto SaveTestImpactGraph(const Fs::path& path, const TestImpactGraph& graph) -> bool
{
    std::error_code ec;
    if (path.has_parent_path())
    {
        Fs::create_directories(path.parent_path(), ec);
    }
    const std::string k_Text = FormatTestImpactGraph(graph);
    return TryReplaceFileContents(path, k_Text).has_value();
}

auto FormatAffectedExplanation(const TestImpactSelection& selection) -> std::string
{
    std::ostringstream out;
    out << "[affected] scope=" << selection.m_ScopeStatus << " reason=" << selection.m_SelectionReason
        << " selected=" << selection.m_Selected.size() << '/' << selection.m_TotalInventory
        << " delta=" << selection.m_DeltaNodes.size();
    if (!selection.m_FallbackReason.empty())
    {
        out << " fallback=" << selection.m_FallbackReason;
    }
    if (selection.m_PartialDueToFilter)
    {
        out << " omitted_by_filter=" << selection.m_OmittedDueToFilter.size();
    }
    if (selection.m_ShardCount > 0)
    {
        out << " shard=" << selection.m_ShardIndex << '/' << selection.m_ShardCount;
    }
    out << '\n';
    for (const auto& id : selection.m_Selected)
    {
        out << "  + " << id;
        if (const auto k_Rit = selection.m_Reasons.find(id);
            k_Rit != selection.m_Reasons.end() && !k_Rit->second.empty())
        {
            out << " [";
            for (size_t i = 0; i < k_Rit->second.size(); ++i)
            {
                if (i > 0)
                {
                    out << ',';
                }
                out << k_Rit->second[i];
            }
            out << ']';
        }
        if (const auto k_Pit = selection.m_ShortestPaths.find(id);
            k_Pit != selection.m_ShortestPaths.end() && !k_Pit->second.empty())
        {
            out << " path=";
            for (size_t i = 0; i < k_Pit->second.size(); ++i)
            {
                if (i > 0)
                {
                    out << " -> ";
                }
                out << k_Pit->second[i];
            }
        }
        out << '\n';
    }
    return out.str();
}

auto FormatImpactReportJson(const TestImpactSelection& selection, const std::string& configKey) -> std::string
{
    std::ostringstream out;
    const auto k_WriteStrVec = [&](const std::vector<std::string>& vec)
    {
        out << '[';
        for (size_t i = 0; i < vec.size(); ++i)
        {
            if (i > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(vec[i]);
        }
        out << ']';
    };
    out << "{\"schema\":\"agni-test-impact-report/1\",\"config_key\":" << Agni::Support::JsonString(configKey)
        << ",\"scope_status\":" << Agni::Support::JsonString(selection.m_ScopeStatus)
        << ",\"selection_reason\":" << Agni::Support::JsonString(selection.m_SelectionReason)
        << ",\"fallback_full\":" << (selection.m_FallbackFull ? "true" : "false")
        << ",\"fallback_reason\":" << Agni::Support::JsonString(selection.m_FallbackReason)
        << ",\"partial_due_to_filter\":" << (selection.m_PartialDueToFilter ? "true" : "false")
        << ",\"total_inventory\":" << selection.m_TotalInventory
        << ",\"selected_count\":" << selection.m_Selected.size() << ",\"excluded_count\":"
        << (selection.m_TotalInventory >= selection.m_Selected.size()
                ? selection.m_TotalInventory - selection.m_Selected.size()
                : 0)
        << ",\"shard_index\":" << selection.m_ShardIndex << ",\"shard_count\":" << selection.m_ShardCount
        << ",\"elapsed_ms\":" << selection.m_ElapsedMs << ",\"delta\":";
    k_WriteStrVec(selection.m_DeltaNodes);
    out << ",\"selected\":";
    k_WriteStrVec(selection.m_Selected);
    out << ",\"omitted_due_to_filter\":";
    k_WriteStrVec(selection.m_OmittedDueToFilter);
    out << ",\"unresolved_failures\":";
    k_WriteStrVec(selection.m_UnresolvedFailuresIncluded);
    out << ",\"reasons\":{";
    size_t rIdx = 0;
    for (const auto& [k_Id, k_List] : selection.m_Reasons)
    {
        if (rIdx++ > 0)
        {
            out << ',';
        }
        out << Agni::Support::JsonString(k_Id) << ':';
        k_WriteStrVec(k_List);
    }
    out << "},\"shortest_paths\":{";
    size_t pIdx = 0;
    for (const auto& [k_Id, k_Path] : selection.m_ShortestPaths)
    {
        if (pIdx++ > 0)
        {
            out << ',';
        }
        out << Agni::Support::JsonString(k_Id) << ':';
        k_WriteStrVec(k_Path);
    }
    out << "}}\n";
    return out.str();
}

} // namespace Agni::Cli
