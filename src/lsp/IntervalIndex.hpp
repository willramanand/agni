#pragma once

// Static stabbing index over byte intervals: which intervals contain an offset,
// in O(k log n) worst case (k = hits) instead of a scan of every
// resolution-index entry per hover / definition (R3b.5).
#include <cstddef>
#include <vector>

namespace Agni::Lsp
{
class IntervalIndex
{
public:
    struct Entry
    {
        size_t m_Start = 0, m_End = 0; // both inclusive, like resolve_at's matching
        size_t m_Id = 0;               // the caller's position of the interval
    };
    IntervalIndex() = default;
    explicit IntervalIndex(std::vector<Entry> entries);
    // Ids of every interval with start <= offset <= end, ascending.
    [[nodiscard]]
    auto Containing(size_t offset) const -> std::vector<size_t>;
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Sorted.size();
    }

private:
    void Collect(size_t node, size_t low, size_t high, size_t limit, size_t offset, std::vector<size_t>& out) const;
    std::vector<Entry> m_Sorted;  // by start, then id
    std::vector<size_t> m_MaxEnd; // segment tree (1-based) of the largest end per sorted range
    size_t m_Leaves = 0;
};
// The hit to report when several intervals contain an offset: the lowest
// `rank(id)` (e.g. LSP severity, error 1 over warning 2), ties to the lowest
// id. `ids` must be non-empty.
template <class Rank>
auto LowestRank(const std::vector<size_t>& ids, Rank rank) -> size_t
{
    size_t best = ids.front();
    for (const size_t k_Id : ids)
    {
        const auto k_Value = rank(k_Id);
        const auto k_BestValue = rank(best);
        if (k_Value < k_BestValue || (k_Value == k_BestValue && k_Id < best))
        {
            best = k_Id;
        }
    }
    return best;
}
} // namespace Agni::Lsp
