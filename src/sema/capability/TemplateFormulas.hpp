#pragma once

#include "language/Capabilities.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <variant>
#include <vector>

namespace Agni
{
struct Structure;
struct Enumeration;
struct TypeTraits;
} // namespace Agni

namespace Agni::CapabilityDetail
{

struct PropNode
{
    std::vector<size_t> m_Inputs, m_Readers;
    size_t m_LastReader = SIZE_MAX;
    bool m_Visited = false;
    size_t m_Component = 0;
    bool m_Queued = false;
};

struct ItemNode
{
    std::vector<size_t> m_Inputs, m_Readers;
    size_t m_LastReader = SIZE_MAX;
    bool m_Visited = false;
    size_t m_Component = 0;
};

auto PostorderReaders(const auto& nodes) -> std::vector<size_t>
{
    struct Frame
    {
        size_t m_Id, m_Next;
    };
    std::vector<uint8_t> vis(nodes.size(), 0);
    std::vector<Frame> stack;
    std::vector<size_t> order;
    order.reserve(nodes.size());
    for (size_t id = 0; id < nodes.size(); ++id)
    {
        if (vis[id])
        {
            continue;
        }
        vis[id] = 1;
        stack.push_back({id, 0});
        while (!stack.empty())
        {
            auto& [current, next] = stack.back();
            const auto& readers = nodes[current].m_Readers;
            if (next == readers.size())
            {
                order.push_back(current);
                stack.pop_back();
            }
            else
            {
                const size_t k_Reader = readers[next++];
                if (!vis[k_Reader])
                {
                    vis[k_Reader] = 1;
                    stack.push_back({k_Reader, 0});
                }
            }
        }
    }
    return order;
}

auto CountItemComponents(std::vector<ItemNode>& nodes) -> size_t;

constexpr auto PropVertex(size_t itemId, CapProp prop) noexcept -> size_t
{
    return itemId * k_CapPropCount + static_cast<size_t>(prop);
}

// Build shared generic CapFormulas for templates after concrete declarations settle.
void BuildTemplateFormulas(const std::vector<std::variant<Structure*, Enumeration*>>& items,
                           const std::unordered_map<const TypeTraits*, size_t>& writers,
                           const std::shared_ptr<CapFormulaGraph>& graph, bool strictPromises);

} // namespace Agni::CapabilityDetail
