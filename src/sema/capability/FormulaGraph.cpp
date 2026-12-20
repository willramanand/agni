#include "sema/capability/FormulaGraph.hpp"

#include "language/Capabilities.hpp"
#include "model/Type.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni {

CapFormulaGraph::CapFormulaGraph() {
    m_Nodes.push_back({CapFormulaNode::Op::ConstFalse, 0, 0, 0, 0});
    m_Nodes.push_back({CapFormulaNode::Op::ConstTrue, 0, 0, 0, 0});
}

uint32_t CapFormulaGraph::InternNode(const CapFormulaNode& node) {
    if (node.m_Op == CapFormulaNode::Op::ConstFalse) {
        return k_False;
    }
    if (node.m_Op == CapFormulaNode::Op::ConstTrue) {
        return k_True;
    }
    const NodeKey key{static_cast<uint8_t>(node.m_Op), node.m_Prop, node.m_ParamIndex, node.m_Lhs,
                      node.m_Rhs};
    const auto [it, fresh] = m_InternMap.emplace(key, static_cast<uint32_t>(m_Nodes.size()));
    if (fresh) {
        m_Nodes.push_back(node);
    }
    return it->second;
}

uint32_t CapFormulaGraph::MakeParam(uint16_t param_index, CapProp prop) {
    return InternNode({CapFormulaNode::Op::Param, static_cast<uint8_t>(prop), param_index, 0, 0});
}

uint32_t CapFormulaGraph::MakeParamOpt(uint16_t param_index, bool is_opt) {
    return InternNode({is_opt ? CapFormulaNode::Op::ParamIsOptional : CapFormulaNode::Op::ParamNotOptional,
                        0, param_index, 0, 0});
}

uint32_t CapFormulaGraph::MakeParamNotLinear(uint16_t param_index) {
    return InternNode({CapFormulaNode::Op::ParamNotLinear, 0, param_index, 0, 0});
}

uint32_t CapFormulaGraph::MakeAnd(uint32_t a, uint32_t b) {
    if (a == k_False || b == k_False) {
        return k_False;
    }
    if (a == k_True) {
        return b;
    }
    if (b == k_True || a == b) {
        return a;
    }
    if (a > b) {
        std::swap(a, b);
    }
    return InternNode({CapFormulaNode::Op::And, 0, 0, a, b});
}

uint32_t CapFormulaGraph::MakeOr(uint32_t a, uint32_t b) {
    if (a == k_True || b == k_True) {
        return k_True;
    }
    if (a == k_False) {
        return b;
    }
    if (b == k_False || a == b) {
        return a;
    }
    if (a > b) {
        std::swap(a, b);
    }
    return InternNode({CapFormulaNode::Op::Or, 0, 0, a, b});
}

uint32_t invert_formula(CapFormulaGraph& graph, uint32_t root_id,
                        std::unordered_map<uint32_t, uint32_t>& memo) {
    if (root_id == CapFormulaGraph::k_False) {
        return CapFormulaGraph::k_True;
    }
    if (root_id == CapFormulaGraph::k_True) {
        return CapFormulaGraph::k_False;
    }
    if (root_id >= graph.m_Nodes.size()) {
        return CapFormulaGraph::k_True;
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
        if (id == CapFormulaGraph::k_False) {
            memo.emplace(id, CapFormulaGraph::k_True);
            continue;
        }
        if (id == CapFormulaGraph::k_True) {
            memo.emplace(id, CapFormulaGraph::k_False);
            continue;
        }
        if (memo.contains(id) || id >= graph.m_Nodes.size()) {
            continue;
        }
        const CapFormulaNode node = graph.m_Nodes[id];
        if (!post && (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or)) {
            stack.push_back({id, true});
            if (!memo.contains(node.m_Rhs)) {
                stack.push_back({node.m_Rhs, false});
            }
            if (!memo.contains(node.m_Lhs)) {
                stack.push_back({node.m_Lhs, false});
            }
            continue;
        }
        uint32_t result = CapFormulaGraph::k_True;
        switch (node.m_Op) {
        case CapFormulaNode::Op::ConstFalse:
            result = CapFormulaGraph::k_True;
            break;
        case CapFormulaNode::Op::ConstTrue:
            result = CapFormulaGraph::k_False;
            break;
        case CapFormulaNode::Op::Param:
            if (node.m_Prop == static_cast<uint8_t>(CapProp::Linear)) {
                result = graph.MakeParamNotLinear(node.m_ParamIndex);
            }
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            result = graph.MakeParamOpt(node.m_ParamIndex, false);
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            result = graph.MakeParamOpt(node.m_ParamIndex, true);
            break;
        case CapFormulaNode::Op::ParamNotLinear:
            result = graph.MakeParam(node.m_ParamIndex, CapProp::Linear);
            break;
        case CapFormulaNode::Op::And: {
            const auto lit = memo.find(node.m_Lhs);
            const auto rit = memo.find(node.m_Rhs);
            const uint32_t l = lit != memo.end() ? lit->second : CapFormulaGraph::k_True;
            const uint32_t r = rit != memo.end() ? rit->second : CapFormulaGraph::k_True;
            result = graph.MakeOr(l, r);
            break;
        }
        case CapFormulaNode::Op::Or: {
            const auto lit = memo.find(node.m_Lhs);
            const auto rit = memo.find(node.m_Rhs);
            const uint32_t l = lit != memo.end() ? lit->second : CapFormulaGraph::k_True;
            const uint32_t r = rit != memo.end() ? rit->second : CapFormulaGraph::k_True;
            result = graph.MakeAnd(l, r);
            break;
        }
        }
        memo.emplace(id, result);
    }
    const auto out = memo.find(root_id);
    return out != memo.end() ? out->second : CapFormulaGraph::k_True;
}

uint32_t
CapFormulaGraph::Substitute(const CapFormulaGraph& src, uint32_t root_id,
                            const std::vector<std::array<uint32_t, k_CapPropCount>>& arg_formulas,
                            const std::vector<uint32_t>& arg_is_opt,
                            const std::vector<uint32_t>& arg_not_opt,
                            std::unordered_map<uint32_t, uint32_t>& memo) {
    if (root_id == k_False || root_id == k_True) {
        return root_id;
    }
    if (root_id >= src.m_Nodes.size()) {
        return k_False;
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
        if (id == k_False || id == k_True) {
            memo.emplace(id, id);
            continue;
        }
        if (memo.contains(id) || id >= src.m_Nodes.size()) {
            continue;
        }
        const CapFormulaNode node = src.m_Nodes[id];
        if (!post && (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or)) {
            stack.push_back({id, true});
            if (!memo.contains(node.m_Rhs)) {
                stack.push_back({node.m_Rhs, false});
            }
            if (!memo.contains(node.m_Lhs)) {
                stack.push_back({node.m_Lhs, false});
            }
            continue;
        }
        uint32_t result = k_False;
        switch (node.m_Op) {
        case CapFormulaNode::Op::ConstFalse:
            result = k_False;
            break;
        case CapFormulaNode::Op::ConstTrue:
            result = k_True;
            break;
        case CapFormulaNode::Op::Param:
            result = node.m_ParamIndex < arg_formulas.size()
                         ? arg_formulas[node.m_ParamIndex][node.m_Prop]
                         : k_False;
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            result = node.m_ParamIndex < arg_is_opt.size() ? arg_is_opt[node.m_ParamIndex] : k_False;
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            result = node.m_ParamIndex < arg_not_opt.size() ? arg_not_opt[node.m_ParamIndex] : k_True;
            break;
        case CapFormulaNode::Op::ParamNotLinear: {
            if (node.m_ParamIndex < arg_formulas.size()) {
                result = invert_formula(
                    *this, arg_formulas[node.m_ParamIndex][static_cast<size_t>(CapProp::Linear)],
                    inv_memo);
            } else {
                result = k_True;
            }
            break;
        }
        case CapFormulaNode::Op::And: {
            const auto lit = memo.find(node.m_Lhs);
            const auto rit = memo.find(node.m_Rhs);
            const uint32_t l = lit != memo.end() ? lit->second : k_False;
            const uint32_t r = rit != memo.end() ? rit->second : k_False;
            result = MakeAnd(l, r);
            break;
        }
        case CapFormulaNode::Op::Or: {
            const auto lit = memo.find(node.m_Lhs);
            const auto rit = memo.find(node.m_Rhs);
            const uint32_t l = lit != memo.end() ? lit->second : k_False;
            const uint32_t r = rit != memo.end() ? rit->second : k_False;
            result = MakeOr(l, r);
            break;
        }
        }
        memo.emplace(id, result);
    }
    const auto out = memo.find(root_id);
    return out != memo.end() ? out->second : k_False;
}

bool CapFormulaGraph::Eval(uint32_t id, const std::vector<Caps>& arg_caps,
                           const std::vector<uint8_t>& arg_is_opt, std::vector<uint8_t>& memo,
                           size_t* eval_count) const {
    if (id == k_False) {
        return false;
    }
    if (id == k_True) {
        return true;
    }
    if (memo.size() <= id) {
        memo.resize(m_Nodes.size(), 0);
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
        if (cur == k_False || cur == k_True || memo[cur] != 0) {
            continue;
        }
        const auto& n = m_Nodes[cur];
        if (!post && (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or)) {
            stack.push_back({cur, true});
            if (n.m_Rhs >= 2 && memo[n.m_Rhs] == 0) {
                stack.push_back({n.m_Rhs, false});
            }
            if (n.m_Lhs >= 2 && memo[n.m_Lhs] == 0) {
                stack.push_back({n.m_Lhs, false});
            }
            continue;
        }
        bool val = false;
        switch (n.m_Op) {
        case CapFormulaNode::Op::ConstFalse:
            val = false;
            break;
        case CapFormulaNode::Op::ConstTrue:
            val = true;
            break;
        case CapFormulaNode::Op::Param:
            val = n.m_ParamIndex < arg_caps.size() &&
                  arg_caps[n.m_ParamIndex].Get(static_cast<CapProp>(n.m_Prop));
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            val = n.m_ParamIndex < arg_is_opt.size() && arg_is_opt[n.m_ParamIndex] != 0;
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            val = n.m_ParamIndex >= arg_is_opt.size() || arg_is_opt[n.m_ParamIndex] == 0;
            break;
        case CapFormulaNode::Op::ParamNotLinear:
            val = n.m_ParamIndex >= arg_caps.size() || !arg_caps[n.m_ParamIndex].m_Linear;
            break;
        case CapFormulaNode::Op::And: {
            const bool lv = n.m_Lhs == k_True || (n.m_Lhs >= 2 && memo[n.m_Lhs] == 2);
            const bool rv = n.m_Rhs == k_True || (n.m_Rhs >= 2 && memo[n.m_Rhs] == 2);
            val = lv && rv;
            break;
        }
        case CapFormulaNode::Op::Or: {
            const bool lv = n.m_Lhs == k_True || (n.m_Lhs >= 2 && memo[n.m_Lhs] == 2);
            const bool rv = n.m_Rhs == k_True || (n.m_Rhs >= 2 && memo[n.m_Rhs] == 2);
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

size_t CapFormulaGraph::UniqueEdges() const noexcept {
    size_t count = 0;
    for (const auto& n : m_Nodes) {
        if (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or) {
            count += 2;
        }
    }
    return count;
}

std::array<bool, k_CapPropCount> CapFormulas::EvalAll(const std::vector<Type>& args,
                                                      size_t* eval_count) const {
    std::array<bool, k_CapPropCount> out{};
    if (!m_Valid || !m_Graph) {
        return out;
    }
    std::vector<Caps> arg_caps(args.size());
    std::vector<uint8_t> arg_is_opt(args.size(), 0);
    for (size_t i = 0; i < args.size(); ++i) {
        arg_caps[i] = args[i].Caps();
        arg_is_opt[i] = args[i].m_Form == Type::Form::Optional ? 1 : 0;
    }
    std::vector<uint8_t> memo(m_Graph->m_Nodes.size(), 0);
    for (size_t p = 0; p < k_CapPropCount; ++p) {
        out[p] = m_Graph->Eval(m_Props[p], arg_caps, arg_is_opt, memo, eval_count);
    }
    return out;
}

std::string CapFormulas::CanonicalText() const {
    if (!m_Valid || !m_Graph) {
        return {};
    }
    const auto& nodes = m_Graph->m_Nodes;
    std::vector<uint8_t> visited(nodes.size(), 0);
    std::vector<uint32_t> ref_counts(nodes.size(), 0);
    std::vector<uint32_t> order;
    struct Frame {
        uint32_t id;
        bool post;
    };
    std::vector<Frame> stack;
    for (size_t p = 0; p < k_CapPropCount; ++p) {
        const uint32_t root = m_Props[p];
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
            if (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or) {
                if (n.m_Lhs < nodes.size()) {
                    ++ref_counts[n.m_Lhs];
                }
                if (n.m_Rhs < nodes.size()) {
                    ++ref_counts[n.m_Rhs];
                }
                if (n.m_Rhs >= 2 && n.m_Rhs < nodes.size() && !visited[n.m_Rhs]) {
                    stack.push_back({n.m_Rhs, false});
                }
                if (n.m_Lhs >= 2 && n.m_Lhs < nodes.size() && !visited[n.m_Lhs]) {
                    stack.push_back({n.m_Lhs, false});
                }
            }
        }
    }
    std::unordered_map<uint32_t, std::string> exprs;
    std::string out = "formulas[";
    uint32_t next_local = 0;
    const auto leaf_str = [](const CapFormulaNode& n) -> std::string {
        switch (n.m_Op) {
        case CapFormulaNode::Op::ConstFalse:
            return "F";
        case CapFormulaNode::Op::ConstTrue:
            return "T";
        case CapFormulaNode::Op::Param:
            return "p" + std::to_string(n.m_ParamIndex) + "." + std::to_string(n.m_Prop);
        case CapFormulaNode::Op::ParamIsOptional:
            return "p" + std::to_string(n.m_ParamIndex) + "?";
        case CapFormulaNode::Op::ParamNotOptional:
            return "!p" + std::to_string(n.m_ParamIndex) + "?";
        case CapFormulaNode::Op::ParamNotLinear:
            return "!p" + std::to_string(n.m_ParamIndex) + ".L";
        default:
            return "?";
        }
    };
    const auto ref_str = [&](uint32_t id) -> std::string {
        if (id == CapFormulaGraph::k_False) {
            return "F";
        }
        if (id == CapFormulaGraph::k_True) {
            return "T";
        }
        if (const auto it = exprs.find(id); it != exprs.end()) {
            return it->second;
        }
        return leaf_str(nodes[id]);
    };
    for (const uint32_t id : order) {
        const auto& n = nodes[id];
        if (n.m_Op != CapFormulaNode::Op::And && n.m_Op != CapFormulaNode::Op::Or) {
            exprs.emplace(id, leaf_str(n));
            continue;
        }
        std::string rhs = std::string(n.m_Op == CapFormulaNode::Op::And ? "&(" : "|(") + ref_str(n.m_Lhs) +
                          "," + ref_str(n.m_Rhs) + ")";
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
    for (size_t p = 0; p < k_CapPropCount; ++p) {
        if (p != 0) {
            out.push_back(',');
        }
        out += ref_str(m_Props[p]);
    }
    out.push_back(']');
    return out;
}

} // namespace Agni
