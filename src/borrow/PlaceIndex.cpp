#include "borrow/PlaceIndex.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "borrow/Work.hpp"

namespace Agni::BorrowPlace
{

auto PlaceIndex::AddLoan(Root root, const std::vector<size_t>& fields, bool exclusive) -> uint32_t
{
    m_Charge(1 + fields.size());
    auto [found, fresh] = m_Roots.try_emplace(root, static_cast<uint32_t>(m_Nodes.size()));
    if (fresh)
    {
        m_Nodes.emplace_back();
    }
    uint32_t at = found->second;
    std::vector<uint32_t> path{at};
    for (const size_t k_Label : fields)
    {
        const uint32_t k_Next = Child(at, k_Label);
        if (k_Next == UINT32_MAX)
        {
            if (m_Nodes.size() >= UINT32_MAX)
            {
                Agni::BorrowInternal::FatalBorrowError("internal error: borrow place index exhausted");
            }
            const auto k_Id = static_cast<uint32_t>(m_Nodes.size());
            m_Edges.emplace(Edge{at, k_Label}, k_Id);
            Node node;
            node.m_Parent = at;
            node.m_Label = k_Label;
            node.m_OriginLabel = m_Origin(k_Label);
            m_Nodes.push_back(node);
            at = k_Id;
        }
        else
        {
            at = k_Next;
        }
        path.push_back(at);
    }
    m_Nodes[at].m_At.Add(exclusive);
    for (const uint32_t k_Id : path)
    {
        m_Nodes[k_Id].m_Subtree.Add(exclusive);
        if (m_Nodes[k_Id].m_OriginLabel)
        {
            m_Nodes[m_Nodes[k_Id].m_Parent].m_OriginChildren.Add(exclusive);
        }
    }
    return at;
}

auto PlaceIndex::Overlapping(Root root, const std::vector<size_t>& fields, bool exclusiveOnly) const -> uint64_t
{
    const auto k_Found = m_Roots.find(root);
    if (k_Found == m_Roots.end())
    {
        return 0;
    }
    m_Charge(1 + fields.size());
    uint32_t at = k_Found->second;
    uint64_t total = 0;
    for (const size_t k_Label : fields)
    {
        const auto& node = m_Nodes[at];
        // A loan on a prefix of the place overlaps it.
        total += node.m_At.Of(exclusiveOnly);
        const uint32_t k_Next = Child(at, k_Label);
        if (m_Origin(k_Label))
        {
            // A returned origin may designate any subplace: every loan below a
            // sibling overlaps; the same origin compares the rest of the path.
            total += node.m_Subtree.Of(exclusiveOnly) - node.m_At.Of(exclusiveOnly);
            if (k_Next == UINT32_MAX)
            {
                return total;
            }
            total -= m_Nodes[k_Next].m_Subtree.Of(exclusiveOnly);
        }
        else
        {
            // A loan through a returned origin here differs from `label`: it
            // overlaps.
            total += node.m_OriginChildren.Of(exclusiveOnly);
        }
        if (k_Next == UINT32_MAX)
        {
            return total;
        }
        at = k_Next;
    }
    // Loans on the place itself and on every extension of it.
    return total + m_Nodes[at].m_Subtree.Of(exclusiveOnly);
}

} // namespace Agni::BorrowPlace
