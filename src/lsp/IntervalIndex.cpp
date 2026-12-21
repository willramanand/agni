// Static stabbing index: intervals sorted by start plus a max-end segment tree.
// A query takes the prefix whose start <= offset and descends only into ranges
// whose largest end reaches it.
#include "lsp/IntervalIndex.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace Agni::Lsp
{
IntervalIndex::IntervalIndex(std::vector<Entry> entries) : m_Sorted(std::move(entries))
{
    std::sort(m_Sorted.begin(), m_Sorted.end(),
              [](const Entry& a, const Entry& b)
              {
                  return a.m_Start != b.m_Start ? a.m_Start < b.m_Start : a.m_Id < b.m_Id;
              });
    m_Leaves = 1;
    while (m_Leaves < m_Sorted.size())
    {
        m_Leaves *= 2;
    }
    m_MaxEnd.assign(2 * m_Leaves, 0);
    for (size_t i = 0; i < m_Sorted.size(); ++i)
    {
        m_MaxEnd[m_Leaves + i] = m_Sorted[i].m_End;
    }
    for (size_t node = m_Leaves - 1; node >= 1; --node)
    {
        m_MaxEnd[node] = std::max(m_MaxEnd[2 * node], m_MaxEnd[2 * node + 1]);
    }
}
void IntervalIndex::Collect(size_t node, size_t low, size_t high, size_t limit, size_t offset,
                            std::vector<size_t>& out) const
{
    // Node covers sorted[low, high); only [0, limit) can start at or before the
    // offset.
    if (low >= limit || m_MaxEnd[node] < offset)
    {
        return;
    }
    if (high - low == 1)
    {
        out.push_back(m_Sorted[low].m_Id);
        return;
    }
    const size_t k_Middle = low + (high - low) / 2;
    Collect(2 * node, low, k_Middle, limit, offset, out);
    Collect(2 * node + 1, k_Middle, high, limit, offset, out);
}
auto IntervalIndex::Containing(size_t offset) const -> std::vector<size_t>
{
    std::vector<size_t> out;
    if (m_Sorted.empty())
    {
        return out;
    }
    const auto k_Limit = static_cast<size_t>(std::upper_bound(m_Sorted.begin(), m_Sorted.end(), offset,
                                                              [](size_t value, const Entry& entry)
                                                              {
                                                                  return value < entry.m_Start;
                                                              }) -
                                             m_Sorted.begin());
    Collect(1, 0, m_Leaves, k_Limit, offset, out);
    std::sort(out.begin(), out.end());
    return out;
}
} // namespace Agni::Lsp
