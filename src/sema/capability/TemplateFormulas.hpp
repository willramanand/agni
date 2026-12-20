#pragma once

#include "language/Capabilities.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <variant>
#include <vector>

namespace Agni {
struct Structure;
struct Enumeration;
struct TypeTraits;
} // namespace Agni

namespace Agni::capability_detail {

struct PropNode {
    std::vector<size_t> inputs, readers;
    size_t last_reader = SIZE_MAX;
    bool visited = false;
    size_t component = 0;
    bool queued = false;
};

struct ItemNode {
    std::vector<size_t> inputs, readers;
    size_t last_reader = SIZE_MAX;
    bool visited = false;
    size_t component = 0;
};

std::vector<size_t> postorder_readers(const auto& nodes) {
    struct Frame {
        size_t id, next;
    };
    std::vector<uint8_t> vis(nodes.size(), 0);
    std::vector<Frame> stack;
    std::vector<size_t> order;
    order.reserve(nodes.size());
    for (size_t id = 0; id < nodes.size(); ++id) {
        if (vis[id]) {
            continue;
        }
        vis[id] = 1;
        stack.push_back({id, 0});
        while (!stack.empty()) {
            auto& [current, next] = stack.back();
            const auto& readers = nodes[current].readers;
            if (next == readers.size()) {
                order.push_back(current);
                stack.pop_back();
            } else {
                const size_t reader = readers[next++];
                if (!vis[reader]) {
                    vis[reader] = 1;
                    stack.push_back({reader, 0});
                }
            }
        }
    }
    return order;
}

size_t count_item_components(std::vector<ItemNode>& nodes);

constexpr size_t prop_vertex(size_t item_id, CapProp prop) noexcept {
    return item_id * k_CapPropCount + static_cast<size_t>(prop);
}

// Build shared generic CapFormulas for templates after concrete declarations settle.
void build_template_formulas(const std::vector<std::variant<Structure*, Enumeration*>>& items,
                             const std::unordered_map<const TypeTraits*, size_t>& writers,
                             const std::shared_ptr<CapFormulaGraph>& graph, bool strict_promises);

} // namespace Agni::capability_detail
