#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Agni
{

struct DemandDelta
{
    std::vector<std::string> m_AddedRoots;
    std::vector<std::string> m_RemovedRoots;
    // Complete updated outgoing edge lists for modified source nodes.
    std::unordered_map<std::string, std::vector<std::string>> m_UpdatedOutgoing;
};

struct DemandUpdateStats
{
    size_t m_AddedReachable = 0;
    size_t m_RemovedReachable = 0;
    size_t m_RetainedViaAlternatePath = 0;
    size_t m_CyclicNodesPruned = 0;
};

// Directed reachability demand graph with outgoing + reverse edges and
// incremental root/edge delta updates preserving cyclic and shared reachability.
class DemandGraph
{
public:
    void Clear();
    void AddRoot(std::string_view node);
    void AddEdge(std::string_view from, std::string_view to);
    void FinalizeFullReachability();

    // Incrementally updates roots and modified nodes' outgoing edges.
    // Guarantees: a removed edge never removes a still-reachable node (including
    // alternate paths or rooted cycles), and unreachable cycles are cleanly pruned.
    auto ApplyDelta(const DemandDelta& delta) -> DemandUpdateStats;

    [[nodiscard]]
    auto IsReachable(std::string_view node) const -> bool;
    [[nodiscard]]
    auto ReachableSet() const -> const std::unordered_set<std::string>&;
    [[nodiscard]]
    auto Roots() const -> const std::unordered_set<std::string>&;
    [[nodiscard]]
    auto Outgoing(std::string_view node) const -> const std::vector<std::string>*;
    [[nodiscard]]
    auto Reverse(std::string_view node) const -> const std::vector<std::string>*;

    // Compares current m_Reachable against a fresh BFS/DFS traversal from m_Roots
    // (returns nullopt on exact match, or a concise diff string on mismatch).
    [[nodiscard]]
    auto VerifyAgainstFullTraversal() const -> std::optional<std::string>;

private:
    std::unordered_set<std::string> m_Roots;
    std::unordered_map<std::string, std::vector<std::string>> m_Outgoing;
    std::unordered_map<std::string, std::vector<std::string>> m_Reverse;
    std::unordered_set<std::string> m_Reachable;
};

} // namespace Agni
