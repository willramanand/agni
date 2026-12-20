#include "sema/capability/FormulaGraph.hpp"

#include "language/Capabilities.hpp"
#include "model/type.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni {

CapFormulaGraph::CapFormulaGraph() {
    nodes.push_back({CapFormulaNode::ConstFalse, 0, 0, 0, 0});
    nodes.push_back({CapFormulaNode::ConstTrue, 0, 0, 0, 0});
}

uint32_t CapFormulaGraph::intern_node(const CapFormulaNode& node) {
    if (node.op == CapFormulaNode::ConstFalse) {
        return kFalse;
    }
    if (node.op == CapFormulaNode::ConstTrue) {
        return kTrue;
    }
    const NodeKey key{static_cast<uint8_t>(node.op), node.prop, node.param_index, node.lhs,
                      node.rhs};
    const auto [it, fresh] = intern_map.emplace(key, static_cast<uint32_t>(nodes.size()));
    if (fresh) {
        nodes.push_back(node);
    }
    return it->second;
}

uint32_t CapFormulaGraph::make_param(uint16_t param_index, CapProp prop) {
    return intern_node({CapFormulaNode::Param, static_cast<uint8_t>(prop), param_index, 0, 0});
}

uint32_t CapFormulaGraph::make_param_opt(uint16_t param_index, bool is_opt) {
    return intern_node({is_opt ? CapFormulaNode::ParamIsOptional : CapFormulaNode::ParamNotOptional,
                        0, param_index, 0, 0});
}

uint32_t CapFormulaGraph::make_param_not_linear(uint16_t param_index) {
    return intern_node({CapFormulaNode::ParamNotLinear, 0, param_index, 0, 0});
}

uint32_t CapFormulaGraph::make_and(uint32_t a, uint32_t b) {
    if (a == kFalse || b == kFalse) {
        return kFalse;
    }
    if (a == kTrue) {
        return b;
    }
    if (b == kTrue || a == b) {
        return a;
    }
    if (a > b) {
        std::swap(a, b);
    }
    return intern_node({CapFormulaNode::And, 0, 0, a, b});
}

uint32_t CapFormulaGraph::make_or(uint32_t a, uint32_t b) {
    if (a == kTrue || b == kTrue) {
        return kTrue;
    }
    if (a == kFalse) {
        return b;
    }
    if (b == kFalse || a == b) {
        return a;
    }
    if (a > b) {
        std::swap(a, b);
    }
    return intern_node({CapFormulaNode::Or, 0, 0, a, b});
}

uint32_t invert_formula(CapFormulaGraph& graph, uint32_t root_id,
                        std::unordered_map<uint32_t, uint32_t>& memo) {
    if (root_id == CapFormulaGraph::kFalse) {
        return CapFormulaGraph::kTrue;
    }
    if (root_id == CapFormulaGraph::kTrue) {
        return CapFormulaGraph::kFalse;
    }
    if (root_id >= graph.nodes.size()) {
        return CapFormulaGraph::kTrue;
    }
    if (const auto hit = memo.find(root_id); hit != memo.end()) {
        return hit->second;
    }
    struct Frame {
        uint32_t id;
        bool post;
    };
    std::vector<Frame> stack;
    stack.push_back({root_id, false});
    while (!stack.empty()) {
        const auto [id, post] = stack.back();
        stack.pop_back();
        if (id == CapFormulaGraph::kFalse) {
            memo.emplace(id, CapFormulaGraph::kTrue);
            continue;
        }
        if (id == CapFormulaGraph::kTrue) {
            memo.emplace(id, CapFormulaGraph::kFalse);
            continue;
        }
        if (memo.contains(id) || id >= graph.nodes.size()) {
            continue;
        }
        const CapFormulaNode node = graph.nodes[id];
        if (!post && (node.op == CapFormulaNode::And || node.op == CapFormulaNode::Or)) {
            stack.push_back({id, true});
            if (!memo.contains(node.rhs)) {
                stack.push_back({node.rhs, false});
            }
            if (!memo.contains(node.lhs)) {
                stack.push_back({node.lhs, false});
            }
            continue;
        }
        uint32_t result = CapFormulaGraph::kTrue;
        switch (node.op) {
        case CapFormulaNode::ConstFalse:
            result = CapFormulaGraph::kTrue;
            break;
        case CapFormulaNode::ConstTrue:
            result = CapFormulaGraph::kFalse;
            break;
        case CapFormulaNode::Param:
            if (node.prop == static_cast<uint8_t>(CapProp::Linear)) {
                result = graph.make_param_not_linear(node.param_index);
            }
            break;
        case CapFormulaNode::ParamIsOptional:
            result = graph.make_param_opt(node.param_index, false);
            break;
        case CapFormulaNode::ParamNotOptional:
            result = graph.make_param_opt(node.param_index, true);
            break;
        case CapFormulaNode::ParamNotLinear:
            result = graph.make_param(node.param_index, CapProp::Linear);
            break;
        case CapFormulaNode::And: {
            const auto lit = memo.find(node.lhs);
            const auto rit = memo.find(node.rhs);
            const uint32_t l = lit != memo.end() ? lit->second : CapFormulaGraph::kTrue;
            const uint32_t r = rit != memo.end() ? rit->second : CapFormulaGraph::kTrue;
            result = graph.make_or(l, r);
            break;
        }
        case CapFormulaNode::Or: {
            const auto lit = memo.find(node.lhs);
            const auto rit = memo.find(node.rhs);
            const uint32_t l = lit != memo.end() ? lit->second : CapFormulaGraph::kTrue;
            const uint32_t r = rit != memo.end() ? rit->second : CapFormulaGraph::kTrue;
            result = graph.make_and(l, r);
            break;
        }
        }
        memo.emplace(id, result);
    }
    const auto out = memo.find(root_id);
    return out != memo.end() ? out->second : CapFormulaGraph::kTrue;
}

uint32_t
CapFormulaGraph::substitute(const CapFormulaGraph& src, uint32_t root_id,
                            const std::vector<std::array<uint32_t, kCapPropCount>>& arg_formulas,
                            const std::vector<uint32_t>& arg_is_opt,
                            const std::vector<uint32_t>& arg_not_opt,
                            std::unordered_map<uint32_t, uint32_t>& memo) {
    if (root_id == kFalse || root_id == kTrue) {
        return root_id;
    }
    if (root_id >= src.nodes.size()) {
        return kFalse;
    }
    if (const auto hit = memo.find(root_id); hit != memo.end()) {
        return hit->second;
    }
    struct Frame {
        uint32_t id;
        bool post;
    };
    std::vector<Frame> stack;
    stack.push_back({root_id, false});
    std::unordered_map<uint32_t, uint32_t> inv_memo;
    while (!stack.empty()) {
        const auto [id, post] = stack.back();
        stack.pop_back();
        if (id == kFalse || id == kTrue) {
            memo.emplace(id, id);
            continue;
        }
        if (memo.contains(id) || id >= src.nodes.size()) {
            continue;
        }
        const CapFormulaNode node = src.nodes[id];
        if (!post && (node.op == CapFormulaNode::And || node.op == CapFormulaNode::Or)) {
            stack.push_back({id, true});
            if (!memo.contains(node.rhs)) {
                stack.push_back({node.rhs, false});
            }
            if (!memo.contains(node.lhs)) {
                stack.push_back({node.lhs, false});
            }
            continue;
        }
        uint32_t result = kFalse;
        switch (node.op) {
        case CapFormulaNode::ConstFalse:
            result = kFalse;
            break;
        case CapFormulaNode::ConstTrue:
            result = kTrue;
            break;
        case CapFormulaNode::Param:
            result = node.param_index < arg_formulas.size()
                         ? arg_formulas[node.param_index][node.prop]
                         : kFalse;
            break;
        case CapFormulaNode::ParamIsOptional:
            result = node.param_index < arg_is_opt.size() ? arg_is_opt[node.param_index] : kFalse;
            break;
        case CapFormulaNode::ParamNotOptional:
            result = node.param_index < arg_not_opt.size() ? arg_not_opt[node.param_index] : kTrue;
            break;
        case CapFormulaNode::ParamNotLinear: {
            if (node.param_index < arg_formulas.size()) {
                result = invert_formula(
                    *this, arg_formulas[node.param_index][static_cast<size_t>(CapProp::Linear)],
                    inv_memo);
            } else {
                result = kTrue;
            }
            break;
        }
        case CapFormulaNode::And: {
            const auto lit = memo.find(node.lhs);
            const auto rit = memo.find(node.rhs);
            const uint32_t l = lit != memo.end() ? lit->second : kFalse;
            const uint32_t r = rit != memo.end() ? rit->second : kFalse;
            result = make_and(l, r);
            break;
        }
        case CapFormulaNode::Or: {
            const auto lit = memo.find(node.lhs);
            const auto rit = memo.find(node.rhs);
            const uint32_t l = lit != memo.end() ? lit->second : kFalse;
            const uint32_t r = rit != memo.end() ? rit->second : kFalse;
            result = make_or(l, r);
            break;
        }
        }
        memo.emplace(id, result);
    }
    const auto out = memo.find(root_id);
    return out != memo.end() ? out->second : kFalse;
}

bool CapFormulaGraph::eval(uint32_t id, const std::vector<Caps>& arg_caps,
                           const std::vector<uint8_t>& arg_is_opt, std::vector<uint8_t>& memo,
                           size_t* eval_count) const {
    if (id == kFalse) {
        return false;
    }
    if (id == kTrue) {
        return true;
    }
    if (memo.size() <= id) {
        memo.resize(nodes.size(), 0);
    }
    if (memo[id] != 0) {
        return memo[id] == 2;
    }
    struct Frame {
        uint32_t node_id;
        bool post;
    };
    std::vector<Frame> stack;
    stack.push_back({id, false});
    while (!stack.empty()) {
        const auto [cur, post] = stack.back();
        stack.pop_back();
        if (cur == kFalse || cur == kTrue || memo[cur] != 0) {
            continue;
        }
        const auto& n = nodes[cur];
        if (!post && (n.op == CapFormulaNode::And || n.op == CapFormulaNode::Or)) {
            stack.push_back({cur, true});
            if (n.rhs >= 2 && memo[n.rhs] == 0) {
                stack.push_back({n.rhs, false});
            }
            if (n.lhs >= 2 && memo[n.lhs] == 0) {
                stack.push_back({n.lhs, false});
            }
            continue;
        }
        bool val = false;
        switch (n.op) {
        case CapFormulaNode::ConstFalse:
            val = false;
            break;
        case CapFormulaNode::ConstTrue:
            val = true;
            break;
        case CapFormulaNode::Param:
            val = n.param_index < arg_caps.size() &&
                  arg_caps[n.param_index].get(static_cast<CapProp>(n.prop));
            break;
        case CapFormulaNode::ParamIsOptional:
            val = n.param_index < arg_is_opt.size() && arg_is_opt[n.param_index] != 0;
            break;
        case CapFormulaNode::ParamNotOptional:
            val = n.param_index >= arg_is_opt.size() || arg_is_opt[n.param_index] == 0;
            break;
        case CapFormulaNode::ParamNotLinear:
            val = n.param_index >= arg_caps.size() || !arg_caps[n.param_index].linear;
            break;
        case CapFormulaNode::And: {
            const bool lv = n.lhs == kTrue || (n.lhs >= 2 && memo[n.lhs] == 2);
            const bool rv = n.rhs == kTrue || (n.rhs >= 2 && memo[n.rhs] == 2);
            val = lv && rv;
            break;
        }
        case CapFormulaNode::Or: {
            const bool lv = n.lhs == kTrue || (n.lhs >= 2 && memo[n.lhs] == 2);
            const bool rv = n.rhs == kTrue || (n.rhs >= 2 && memo[n.rhs] == 2);
            val = lv || rv;
            break;
        }
        }
        memo[cur] = val ? 2 : 1;
        if (eval_count) {
            ++(*eval_count);
        }
    }
    return memo[id] == 2;
}

size_t CapFormulaGraph::unique_edges() const noexcept {
    size_t count = 0;
    for (const auto& n : nodes) {
        if (n.op == CapFormulaNode::And || n.op == CapFormulaNode::Or) {
            count += 2;
        }
    }
    return count;
}

std::array<bool, kCapPropCount> CapFormulas::eval_all(const std::vector<Type>& args,
                                                      size_t* eval_count) const {
    std::array<bool, kCapPropCount> out{};
    if (!valid || !graph) {
        return out;
    }
    std::vector<Caps> arg_caps(args.size());
    std::vector<uint8_t> arg_is_opt(args.size(), 0);
    for (size_t i = 0; i < args.size(); ++i) {
        arg_caps[i] = args[i].caps();
        arg_is_opt[i] = args[i].form == Type::Optional ? 1 : 0;
    }
    std::vector<uint8_t> memo(graph->nodes.size(), 0);
    for (size_t p = 0; p < kCapPropCount; ++p) {
        out[p] = graph->eval(props[p], arg_caps, arg_is_opt, memo, eval_count);
    }
    return out;
}

std::string CapFormulas::canonical_text() const {
    if (!valid || !graph) {
        return {};
    }
    const auto& nodes = graph->nodes;
    std::vector<uint8_t> visited(nodes.size(), 0);
    std::vector<uint32_t> ref_counts(nodes.size(), 0);
    std::vector<uint32_t> order;
    struct Frame {
        uint32_t id;
        bool post;
    };
    std::vector<Frame> stack;
    for (size_t p = 0; p < kCapPropCount; ++p) {
        const uint32_t root = props[p];
        if (root < 2 || root >= nodes.size()) {
            continue;
        }
        ++ref_counts[root];
        if (visited[root]) {
            continue;
        }
        stack.push_back({root, false});
        while (!stack.empty()) {
            const auto [id, post] = stack.back();
            stack.pop_back();
            if (post) {
                order.push_back(id);
                continue;
            }
            if (visited[id]) {
                continue;
            }
            visited[id] = 1;
            stack.push_back({id, true});
            const auto& n = nodes[id];
            if (n.op == CapFormulaNode::And || n.op == CapFormulaNode::Or) {
                if (n.lhs < nodes.size()) {
                    ++ref_counts[n.lhs];
                }
                if (n.rhs < nodes.size()) {
                    ++ref_counts[n.rhs];
                }
                if (n.rhs >= 2 && n.rhs < nodes.size() && !visited[n.rhs]) {
                    stack.push_back({n.rhs, false});
                }
                if (n.lhs >= 2 && n.lhs < nodes.size() && !visited[n.lhs]) {
                    stack.push_back({n.lhs, false});
                }
            }
        }
    }
    std::unordered_map<uint32_t, std::string> exprs;
    std::string out = "formulas[";
    uint32_t next_local = 0;
    const auto leaf_str = [](const CapFormulaNode& n) -> std::string {
        switch (n.op) {
        case CapFormulaNode::ConstFalse:
            return "F";
        case CapFormulaNode::ConstTrue:
            return "T";
        case CapFormulaNode::Param:
            return "p" + std::to_string(n.param_index) + "." + std::to_string(n.prop);
        case CapFormulaNode::ParamIsOptional:
            return "p" + std::to_string(n.param_index) + "?";
        case CapFormulaNode::ParamNotOptional:
            return "!p" + std::to_string(n.param_index) + "?";
        case CapFormulaNode::ParamNotLinear:
            return "!p" + std::to_string(n.param_index) + ".L";
        default:
            return "?";
        }
    };
    const auto ref_str = [&](uint32_t id) -> std::string {
        if (id == CapFormulaGraph::kFalse) {
            return "F";
        }
        if (id == CapFormulaGraph::kTrue) {
            return "T";
        }
        if (const auto it = exprs.find(id); it != exprs.end()) {
            return it->second;
        }
        return leaf_str(nodes[id]);
    };
    for (const uint32_t id : order) {
        const auto& n = nodes[id];
        if (n.op != CapFormulaNode::And && n.op != CapFormulaNode::Or) {
            exprs.emplace(id, leaf_str(n));
            continue;
        }
        std::string rhs = std::string(n.op == CapFormulaNode::And ? "&(" : "|(") + ref_str(n.lhs) +
                          "," + ref_str(n.rhs) + ")";
        if (ref_counts[id] > 1) {
            std::string label = "n" + std::to_string(next_local++);
            out += label;
            out += '=';
            out += rhs;
            out += ';';
            exprs.emplace(id, std::move(label));
        } else {
            exprs.emplace(id, std::move(rhs));
        }
    }
    for (size_t p = 0; p < kCapPropCount; ++p) {
        if (p != 0) {
            out.push_back(',');
        }
        out += ref_str(props[p]);
    }
    out.push_back(']');
    return out;
}

} // namespace Agni
