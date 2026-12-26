#include "partition/DemandGraph.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
void AppendUniqueEdge(std::vector<std::string>& edges, const std::string& target)
{
    if (std::ranges::find(edges, target) == edges.end())
    {
        edges.push_back(target);
    }
}

void RemoveReverseEdge(std::unordered_map<std::string, std::vector<std::string>>& reverseMap,
                       const std::string& target, const std::string& src)
{
    const auto k_It = reverseMap.find(target);
    if (k_It == reverseMap.end())
    {
        return;
    }
    auto& preds = k_It->second;
    std::erase(preds, src);
    if (preds.empty())
    {
        reverseMap.erase(k_It);
    }
}

auto DeduplicateTargets(const std::vector<std::string>& rawTargets) -> std::vector<std::string>
{
    std::vector<std::string> uniqueTargets;
    uniqueTargets.reserve(rawTargets.size());
    std::unordered_set<std::string_view> seen;
    seen.reserve(rawTargets.size());
    for (const auto& target : rawTargets)
    {
        if (seen.insert(target).second)
        {
            uniqueTargets.push_back(target);
        }
    }
    return uniqueTargets;
}

auto FormatSampleList(const std::vector<std::string>& items, size_t maxItems) -> std::string
{
    std::string out;
    const size_t k_Count = std::min(items.size(), maxItems);
    for (size_t i = 0; i < k_Count; ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += items[i];
    }
    if (items.size() > maxItems)
    {
        out += ", ... (+" + std::to_string(items.size() - maxItems) + " more)";
    }
    return out;
}
} // namespace

void DemandGraph::Clear()
{
    m_Roots.clear();
    m_Outgoing.clear();
    m_Reverse.clear();
    m_Reachable.clear();
}

void DemandGraph::AddRoot(std::string_view node)
{
    m_Roots.emplace(node);
}

void DemandGraph::AddEdge(std::string_view from, std::string_view to)
{
    const std::string k_From(from);
    const std::string k_To(to);
    AppendUniqueEdge(m_Outgoing[k_From], k_To);
    AppendUniqueEdge(m_Reverse[k_To], k_From);
}

void DemandGraph::FinalizeFullReachability()
{
    m_Reachable.clear();
    std::vector<std::string> worklist;
    worklist.reserve(m_Roots.size());
    for (const auto& root : m_Roots)
    {
        if (m_Reachable.insert(root).second)
        {
            worklist.push_back(root);
        }
    }
    while (!worklist.empty())
    {
        const std::string k_Cur = std::move(worklist.back());
        worklist.pop_back();
        const auto k_It = m_Outgoing.find(k_Cur);
        if (k_It == m_Outgoing.end())
        {
            continue;
        }
        for (const auto& next : k_It->second)
        {
            if (m_Reachable.insert(next).second)
            {
                worklist.push_back(next);
            }
        }
    }
}

auto DemandGraph::ApplyDelta(const DemandDelta& delta) -> DemandUpdateStats
{
    DemandUpdateStats stats;
    std::vector<std::string> newWork;
    std::vector<std::string> suspects;

    for (const auto& removed : delta.m_RemovedRoots)
    {
        if (m_Roots.erase(removed) > 0)
        {
            suspects.push_back(removed);
        }
    }
    for (const auto& added : delta.m_AddedRoots)
    {
        if (m_Roots.insert(added).second)
        {
            newWork.push_back(added);
        }
    }

    for (const auto& [k_Src, k_RawTargets] : delta.m_UpdatedOutgoing)
    {
        std::vector<std::string> newTargets = DeduplicateTargets(k_RawTargets);
        std::unordered_set<std::string_view> newSet;
        newSet.reserve(newTargets.size());
        for (const auto& target : newTargets)
        {
            newSet.insert(target);
        }

        const bool k_SrcReachable = m_Reachable.contains(k_Src);
        std::unordered_set<std::string_view> oldSet;
        const auto k_OldIt = m_Outgoing.find(k_Src);
        if (k_OldIt != m_Outgoing.end())
        {
            oldSet.reserve(k_OldIt->second.size());
            for (const auto& oldTarget : k_OldIt->second)
            {
                oldSet.insert(oldTarget);
                if (!newSet.contains(oldTarget))
                {
                    RemoveReverseEdge(m_Reverse, oldTarget, k_Src);
                    if (k_SrcReachable && m_Reachable.contains(oldTarget))
                    {
                        suspects.push_back(oldTarget);
                    }
                }
            }
        }

        for (const auto& target : newTargets)
        {
            if (!oldSet.contains(target))
            {
                AppendUniqueEdge(m_Reverse[target], k_Src);
                if (k_SrcReachable && !m_Reachable.contains(target))
                {
                    newWork.push_back(target);
                }
            }
        }

        if (newTargets.empty())
        {
            if (k_OldIt != m_Outgoing.end())
            {
                m_Outgoing.erase(k_OldIt);
            }
        }
        else
        {
            m_Outgoing[k_Src] = std::move(newTargets);
        }
    }

    // Expand additions forward first so newly wired alternate paths are present
    // before evaluating suspect subgraphs. Any node added only from a source
    // that itself turns out unreachable is swept into `candidates` below.
    std::unordered_set<std::string> newlyAdded;
    while (!newWork.empty())
    {
        const std::string k_Cur = std::move(newWork.back());
        newWork.pop_back();
        if (!m_Reachable.insert(k_Cur).second)
        {
            continue;
        }
        newlyAdded.insert(k_Cur);
        const auto k_It = m_Outgoing.find(k_Cur);
        if (k_It == m_Outgoing.end())
        {
            continue;
        }
        for (const auto& next : k_It->second)
        {
            if (!m_Reachable.contains(next))
            {
                newWork.push_back(next);
            }
        }
    }

    // Collect affected candidate subgraph forward from suspects within m_Reachable.
    std::unordered_set<std::string> candidates;
    std::vector<std::string> candWork;
    for (const auto& suspect : suspects)
    {
        if (m_Reachable.contains(suspect) && candidates.insert(suspect).second)
        {
            candWork.push_back(suspect);
        }
    }
    while (!candWork.empty())
    {
        const std::string k_Cur = std::move(candWork.back());
        candWork.pop_back();
        const auto k_It = m_Outgoing.find(k_Cur);
        if (k_It == m_Outgoing.end())
        {
            continue;
        }
        for (const auto& next : k_It->second)
        {
            if (m_Reachable.contains(next) && candidates.insert(next).second)
            {
                candWork.push_back(next);
            }
        }
    }

    if (!candidates.empty())
    {
        // Re-mark candidates still rooted or fed from surviving (m_Reachable \ candidates) nodes.
        std::unordered_set<std::string> retained;
        std::vector<std::string> remarkWork;
        for (const auto& cand : candidates)
        {
            bool stillReachable = m_Roots.contains(cand);
            if (!stillReachable)
            {
                const auto k_RevIt = m_Reverse.find(cand);
                if (k_RevIt != m_Reverse.end())
                {
                    for (const auto& pred : k_RevIt->second)
                    {
                        if (m_Reachable.contains(pred) && !candidates.contains(pred))
                        {
                            stillReachable = true;
                            break;
                        }
                    }
                }
            }
            if (stillReachable && retained.insert(cand).second)
            {
                remarkWork.push_back(cand);
            }
        }

        while (!remarkWork.empty())
        {
            const std::string k_Cur = std::move(remarkWork.back());
            remarkWork.pop_back();
            const auto k_It = m_Outgoing.find(k_Cur);
            if (k_It == m_Outgoing.end())
            {
                continue;
            }
            for (const auto& next : k_It->second)
            {
                if (candidates.contains(next) && retained.insert(next).second)
                {
                    remarkWork.push_back(next);
                }
            }
        }

        std::unordered_set<std::string> pruned;
        for (const auto& cand : candidates)
        {
            if (retained.contains(cand))
            {
                if (!newlyAdded.contains(cand))
                {
                    ++stats.m_RetainedViaAlternatePath;
                }
            }
            else
            {
                m_Reachable.erase(cand);
                pruned.insert(cand);
                if (!newlyAdded.contains(cand))
                {
                    ++stats.m_RemovedReachable;
                }
            }
        }

        // Compute exact Tarjan SCCs over `pruned` so only nodes in an SCC of
        // size >= 2 or with a self-loop contribute to m_CyclicNodesPruned.
        std::unordered_map<std::string_view, size_t> prunedId;
        prunedId.reserve(pruned.size());
        std::vector<std::string_view> prunedNodes;
        prunedNodes.reserve(pruned.size());
        for (const auto& node : pruned)
        {
            prunedId.emplace(node, prunedNodes.size());
            prunedNodes.push_back(node);
        }

        const size_t k_N = prunedNodes.size();
        std::vector<std::vector<size_t>> adj(k_N);
        std::vector<uint8_t> hasSelfLoop(k_N, 0);
        for (size_t u = 0; u < k_N; ++u)
        {
            const auto k_OutIt = m_Outgoing.find(std::string(prunedNodes[u]));
            if (k_OutIt == m_Outgoing.end())
            {
                continue;
            }
            for (const auto& next : k_OutIt->second)
            {
                const auto k_IdIt = prunedId.find(next);
                if (k_IdIt == prunedId.end())
                {
                    continue;
                }
                if (k_IdIt->second == u)
                {
                    hasSelfLoop[u] = 1;
                }
                adj[u].push_back(k_IdIt->second);
            }
        }

        std::vector<size_t> index(k_N, k_N);
        std::vector<size_t> lowlink(k_N, 0);
        std::vector<uint8_t> onStack(k_N, 0);
        std::vector<size_t> tarjanStack;
        tarjanStack.reserve(k_N);
        size_t nextIndex = 0;

        struct Frame
        {
            size_t m_Node = 0;
            size_t m_EdgeIdx = 0;
        };
        std::vector<Frame> callStack;
        callStack.reserve(k_N);

        for (size_t start = 0; start < k_N; ++start)
        {
            if (index[start] != k_N)
            {
                continue;
            }
            index[start] = nextIndex;
            lowlink[start] = nextIndex;
            ++nextIndex;
            tarjanStack.push_back(start);
            onStack[start] = 1;
            callStack.push_back({start, 0});

            while (!callStack.empty())
            {
                Frame& top = callStack.back();
                const size_t k_U = top.m_Node;
                if (top.m_EdgeIdx < adj[k_U].size())
                {
                    const size_t k_V = adj[k_U][top.m_EdgeIdx++];
                    if (index[k_V] == k_N)
                    {
                        index[k_V] = nextIndex;
                        lowlink[k_V] = nextIndex;
                        ++nextIndex;
                        tarjanStack.push_back(k_V);
                        onStack[k_V] = 1;
                        callStack.push_back({k_V, 0});
                    }
                    else if (onStack[k_V] != 0)
                    {
                        lowlink[k_U] = std::min(lowlink[k_U], index[k_V]);
                    }
                    continue;
                }

                callStack.pop_back();
                if (!callStack.empty())
                {
                    const size_t k_Parent = callStack.back().m_Node;
                    lowlink[k_Parent] = std::min(lowlink[k_Parent], lowlink[k_U]);
                }

                if (lowlink[k_U] == index[k_U])
                {
                    size_t sccSize = 0;
                    size_t member = k_N;
                    while (!tarjanStack.empty())
                    {
                        const size_t k_W = tarjanStack.back();
                        tarjanStack.pop_back();
                        onStack[k_W] = 0;
                        ++sccSize;
                        member = k_W;
                        if (k_W == k_U)
                        {
                            break;
                        }
                    }
                    if (sccSize >= 2)
                    {
                        stats.m_CyclicNodesPruned += sccSize;
                    }
                    else if (sccSize == 1 && member < k_N && hasSelfLoop[member] != 0)
                    {
                        ++stats.m_CyclicNodesPruned;
                    }
                }
            }
        }
    }

    for (const auto& added : newlyAdded)
    {
        if (m_Reachable.contains(added))
        {
            ++stats.m_AddedReachable;
        }
    }

    return stats;
}

auto DemandGraph::IsReachable(std::string_view node) const -> bool
{
    return m_Reachable.contains(std::string(node));
}

auto DemandGraph::ReachableSet() const -> const std::unordered_set<std::string>&
{
    return m_Reachable;
}

auto DemandGraph::Roots() const -> const std::unordered_set<std::string>&
{
    return m_Roots;
}

auto DemandGraph::Outgoing(std::string_view node) const -> const std::vector<std::string>*
{
    const auto k_It = m_Outgoing.find(std::string(node));
    return k_It == m_Outgoing.end() ? nullptr : &k_It->second;
}

auto DemandGraph::Reverse(std::string_view node) const -> const std::vector<std::string>*
{
    const auto k_It = m_Reverse.find(std::string(node));
    return k_It == m_Reverse.end() ? nullptr : &k_It->second;
}

auto DemandGraph::VerifyAgainstFullTraversal() const -> std::optional<std::string>
{
    std::unordered_set<std::string> fresh;
    std::vector<std::string> worklist;
    worklist.reserve(m_Roots.size());
    for (const auto& root : m_Roots)
    {
        if (fresh.insert(root).second)
        {
            worklist.push_back(root);
        }
    }
    while (!worklist.empty())
    {
        const std::string k_Cur = std::move(worklist.back());
        worklist.pop_back();
        const auto k_It = m_Outgoing.find(k_Cur);
        if (k_It == m_Outgoing.end())
        {
            continue;
        }
        for (const auto& next : k_It->second)
        {
            if (fresh.insert(next).second)
            {
                worklist.push_back(next);
            }
        }
    }

    if (fresh == m_Reachable)
    {
        return std::nullopt;
    }

    std::vector<std::string> missing;
    std::vector<std::string> extra;
    for (const auto& node : fresh)
    {
        if (!m_Reachable.contains(node))
        {
            missing.push_back(node);
        }
    }
    for (const auto& node : m_Reachable)
    {
        if (!fresh.contains(node))
        {
            extra.push_back(node);
        }
    }
    std::ranges::sort(missing);
    std::ranges::sort(extra);

    std::string diff = "demand graph mismatch:";
    if (!missing.empty())
    {
        diff += " missing=[" + FormatSampleList(missing, 8) + "]";
    }
    if (!extra.empty())
    {
        diff += " extra=[" + FormatSampleList(extra, 8) + "]";
    }
    return diff;
}

} // namespace Agni
