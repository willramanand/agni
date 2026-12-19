#include "capability_graph.hpp"

#include "language/capabilities.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/traits.h"
#include "model/type.h"
#include "platform/environment.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace crux {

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

namespace {
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` does not inherit linearity from an optional
// field (`cmd: Cmd?`).
bool drop_fn_releases(const TypeTraits& traits, const Type& field) {
    return traits.destructor && !traits.enumeration && field.form == Type::Optional;
}

std::string_view task_policy_of(const Function& f) {
    for (const auto& a : f.annotations) {
        if (a.space == "task") {
            return a.name;
        }
    }
    return {};
}

template <typename Item, typename Visit> void each_field(const Item& item, const Visit& visit) {
    if constexpr (requires { item.fields; }) {
        for (const auto& field : item.fields) {
            visit(field.type);
        }
    } else {
        for (const auto& variant : item.variants) {
            for (const auto& field : variant.fields) {
                visit(field.type);
            }
        }
    }
}

template <typename Item> bool is_view_type(const Item& item) {
    if constexpr (requires { item.ref_struct; }) {
        return item.ref_struct;
    } else {
        return item.ref_enum;
    }
}

template <typename Item> bool is_meta_descriptor(const Item& item) {
    if constexpr (requires { item.fields; }) {
        const auto* root = item.instance_of ? item.instance_of : &item;
        const std::string_view n = root->type.name.str();
        return n == "std.meta.Field" || n == "std.meta.Variant" || n == "std.meta.Type" ||
               n == "std.meta.Method";
    }
    return false;
}

template <typename Item> const Item* root_decl(const Item& item) {
    return item.instance_of ? item.instance_of : &item;
}

// Visit every (writer_traits*, target_prop) read when computing `prop` of `type`.
// Leaf rules match Caps::combine in model/type.h.
template <typename OnNominal, typename OnParam>
void walk_type_prop(const Type& type, CapProp prop, OnNominal&& on_nominal, OnParam&& on_param) {
    switch (cap_leaf_rule(type.form)) {
    case CapLeafRule::Nominal:
        on_nominal(type, prop);
        return;
    case CapLeafRule::Parameter:
        on_param(type, prop);
        return;
    case CapLeafRule::RawPointer:
    case CapLeafRule::FnPointer:
    case CapLeafRule::Interface:
        return;
    case CapLeafRule::SharedRef:
        if (type.element && prop == CapProp::MutableBorrows) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        if (type.element && type.element->form != Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.element, CapProp::Share, on_nominal, on_param);
        }
        return;
    case CapLeafRule::MutRef:
        if (type.element && type.element->form != Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer)) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Owner:
        if (!type.element) {
            return;
        }
        if (prop == CapProp::Copyable || prop == CapProp::Cleanup || prop == CapProp::Plain ||
            prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.element->form == Type::Interface &&
            (prop == CapProp::Share || prop == CapProp::Transfer || prop == CapProp::ReloadSafe)) {
            return;
        }
        walk_type_prop(*type.element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Optional:
        if (!type.element || prop == CapProp::Plain || prop == CapProp::NullableZeroValid) {
            return;
        }
        walk_type_prop(*type.element,
                       prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop, on_nominal,
                       on_param);
        return;
    case CapLeafRule::Array:
        if (!type.element || prop == CapProp::NullableZeroValid) {
            return;
        }
        if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) &&
            type.length == Type::unsized) {
            return;
        }
        walk_type_prop(*type.element, prop, on_nominal, on_param);
        return;
    case CapLeafRule::Result:
        if (prop == CapProp::Results || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid) {
            return;
        }
        if (type.element) {
            walk_type_prop(*type.element, prop, on_nominal, on_param);
        }
        if (type.error) {
            walk_type_prop(*type.error, prop, on_nominal, on_param);
        }
        return;
    case CapLeafRule::Tuple:
        if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
            prop == CapProp::NullableZeroValid || prop == CapProp::LoanDrop) {
            return;
        }
        if (type.params) {
            for (const auto& elem : *type.params) {
                walk_type_prop(elem, prop, on_nominal, on_param);
            }
        }
        return;
    }
}

template <typename Instance>
bool derive_linear_root(const Instance& instance, bool declared_linear) {
    if constexpr (requires { instance.instance_of->ref_struct; }) {
        if (instance.instance_of->closure || instance.instance_of->async_fn) {
            return declared_linear;
        }
        if (instance.instance_of->ref_struct || instance.type.traits->never_drops ||
            is_meta_descriptor(*instance.instance_of)) {
            return declared_linear;
        }
    } else {
        if (instance.instance_of->ref_enum) {
            return declared_linear;
        }
    }
    const auto& declared = instance.instance_of->generics;
    for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
        if (declared[i].linear && instance.instance_args[i].contains_linear()) {
            return true;
        }
    }
    return declared_linear;
}

template <typename Item>
bool override_satisfied(const Item& root, const std::vector<uint8_t>& needs,
                        const std::vector<Type>& args) {
    static constexpr std::pair<CapProp, uint8_t> table[] = {
        {CapProp::Share, marker_need_share},
        {CapProp::Transfer, marker_need_transfer},
        {CapProp::ReloadSafe, marker_need_reload_safe},
        {CapProp::Copyable, marker_need_copy},
        {CapProp::Plain, marker_need_plain},
    };
    (void)root;
    for (size_t i = 0; i < needs.size() && i < args.size(); ++i) {
        if (needs[i] == 0) {
            continue;
        }
        const Caps arg_caps = args[i].caps();
        for (const auto& [req_prop, bit] : table) {
            if ((needs[i] & bit) && !arg_caps.get(req_prop)) {
                return false;
            }
        }
    }
    return true;
}

template <typename Decl> bool is_tuple_decl(const Decl& decl) {
    if constexpr (requires { decl.tuple; }) {
        return decl.tuple;
    }
    return false;
}

template <typename Decl> bool copy_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.public_symbol) {
        return true;
    }
    if (decl.promised_copy) {
        return decl.copy_needs.empty() || override_satisfied(decl, decl.copy_needs, args);
    }
    if (decl.promised_plain) {
        return decl.plain_needs.empty() || override_satisfied(decl, decl.plain_needs, args);
    }
    return false;
}

template <typename Decl> bool plain_promise_holds(const Decl& decl, const std::vector<Type>& args) {
    if (is_tuple_decl(decl) || !decl.public_symbol) {
        return true;
    }
    return decl.promised_plain &&
           (decl.plain_needs.empty() || override_satisfied(decl, decl.plain_needs, args));
}

template <typename Item> bool async_marker_satisfied(const Item& item, CapProp prop) {
    if constexpr (requires { item.async_fn; }) {
        const auto* root = root_decl(item);
        const auto* fn = root->async_fn;
        if (!fn) {
            return true;
        }
        const auto policy = task_policy_of(*fn);
        if (policy == "local" || (prop == CapProp::Share && policy == "no_share")) {
            return false;
        }
        for (size_t i = 0; i < fn->parameters.size(); ++i) {
            const Type* param_type = &fn->parameters[i].type;
            if (item.instance_of) {
                if (!item.async_slots.empty() && i >= item.async_slots.size()) {
                    return false;
                }
                const size_t idx = item.async_slots.empty() ? i : item.async_slots[i].value;
                if (idx >= item.fields.size()) {
                    return false;
                }
                param_type = &item.fields[idx].type;
            }
            if (!param_type->caps().get(prop)) {
                return false;
            }
        }
        return true;
    } else {
        (void)item;
        (void)prop;
        return true;
    }
}

void apply_instance_overrides(TypeTraits& traits, const Structure& template_struct) {
    if (template_struct.closure_once) {
        traits.copyable = false;
    }
    if (template_struct.closure) {
        traits.reload_safe = false;
        traits.plain = false;
        traits.zero_valid = false;
    }
    if (template_struct.async_fn) {
        traits.copyable = false;
        traits.cleanup = true;
        traits.released_linear = true;
        traits.linear_root = false;
        traits.linear = false;
        traits.plain = false;
        traits.zero_valid = false;
    }
}

template <typename Item>
void settle_traits_direct(TypeTraits& traits, const Item& item, bool interior, bool no_padding,
                          bool strict_promises = false) {
    const auto* root = root_decl(item);
    bool is_closure = false;
    bool is_async = false;
    bool is_c_union = false;
    bool is_c_opaque = false;
    bool is_c_enum = false;
    bool is_enum = false;
    if constexpr (requires { item.fields; }) {
        is_closure = root->closure != nullptr;
        is_async = root->async_fn != nullptr;
        is_c_union = root->c_union;
        is_c_opaque = root->c_opaque;
        is_c_enum = root->c_enum;
    } else {
        is_enum = true;
        traits.enumeration = true;
    }
    traits.interior_root = traits.interior_root || interior;

    auto storage = Caps::aggregate(traits.destructor, traits.linear_root);
    traits.results = false;
    traits.linear = traits.linear_root;
    traits.released_linear = false;
    traits.interior = traits.interior_root;
    traits.mutable_borrows = false;
    traits.loan_drop = false;
    bool share = !traits.interior_root;
    bool transfer = true;
    bool reload_safe = !traits.borrows && !is_closure;
    bool plain = !is_enum && !traits.parametric && !traits.never_drops && !traits.destructor &&
                 !is_c_union && !is_c_opaque && !is_closure && !is_async && no_padding;
    bool zero_valid =
        !is_enum && (is_c_enum || (!traits.parametric && !traits.never_drops &&
                                   !traits.destructor && !is_c_opaque && !is_closure && !is_async));

    each_field(item, [&](const Type& t) {
        const Caps fc = t.caps();
        traits.mutable_borrows = traits.mutable_borrows || fc.mutable_borrows;
        traits.loan_drop = traits.loan_drop || (!traits.never_drops && fc.loan_drop);
        if (traits.never_drops) {
            storage.copyable = storage.copyable && fc.copyable;
        } else {
            storage.copyable = storage.copyable && fc.copyable;
            storage.cleanup = storage.cleanup || fc.cleanup;
        }
        traits.results = traits.results || fc.results;
        traits.linear =
            traits.linear || (!traits.never_drops && fc.linear && !drop_fn_releases(traits, t));
        traits.released_linear =
            traits.released_linear ||
            (!traits.never_drops &&
             ((fc.linear && drop_fn_releases(traits, t)) || fc.released_linear));
        traits.interior = traits.interior || fc.interior;
        share = share && fc.share;
        transfer = transfer && fc.transfer;
        reload_safe = reload_safe && fc.reload_safe;
        plain = plain && fc.plain;
        zero_valid = zero_valid && (is_c_enum || fc.zero_valid);
    });

    if (root->not_share || traits.interior_root) {
        share = false;
    } else if constexpr (requires { item.async_fn; }) {
        if (root->async_fn) {
            share = async_marker_satisfied(item, CapProp::Share);
        } else if (root->unsafe_share) {
            share = override_satisfied(*root, root->share_needs, item.instance_args);
        }
    } else if (root->unsafe_share) {
        share = override_satisfied(*root, root->share_needs, item.instance_args);
    }

    if (root->not_transfer) {
        transfer = false;
    } else if constexpr (requires { item.async_fn; }) {
        if (root->async_fn) {
            transfer = async_marker_satisfied(item, CapProp::Transfer);
        } else if (root->unsafe_transfer) {
            transfer = override_satisfied(*root, root->transfer_needs, item.instance_args);
        }
    } else if (root->unsafe_transfer) {
        transfer = override_satisfied(*root, root->transfer_needs, item.instance_args);
    }

    if (root->not_reload_safe || traits.borrows || is_closure) {
        reload_safe = false;
    } else if (root->unsafe_reload_safe) {
        reload_safe = override_satisfied(*root, root->reload_safe_needs, item.instance_args);
    }

    if (root->not_copy) {
        storage.copyable = false;
        plain = false;
    } else if (strict_promises) {
        if (!copy_promise_holds(*root, item.instance_args)) {
            storage.copyable = false;
        }
        if (!plain_promise_holds(*root, item.instance_args)) {
            plain = false;
        }
    }

    traits.copyable = storage.copyable;
    traits.cleanup = storage.cleanup;
    traits.share = share;
    traits.transfer = transfer;
    traits.reload_safe = reload_safe;
    traits.plain = plain;
    traits.zero_valid = zero_valid;
}

template <typename Instance>
void apply_formula_eval(const Instance& instance, TypeTraits& traits, bool no_padding,
                        bool strict_promises) {
    const auto& decl = *instance.instance_of;
    const auto vals = decl.cap_formulas.eval_all(instance.instance_args);
    traits.destructor = decl.destructor != nullptr;
    if constexpr (!requires { instance.fields; }) {
        traits.enumeration = true;
    }
    traits.copyable = !decl.not_copy && vals[static_cast<size_t>(CapProp::Copyable)];
    traits.cleanup = vals[static_cast<size_t>(CapProp::Cleanup)];
    traits.results = vals[static_cast<size_t>(CapProp::Results)];
    traits.linear_root = vals[static_cast<size_t>(CapProp::LinearRoot)];
    traits.linear = vals[static_cast<size_t>(CapProp::Linear)];
    traits.released_linear = vals[static_cast<size_t>(CapProp::ReleasedLinear)];
    traits.interior = vals[static_cast<size_t>(CapProp::Interior)];
    traits.mutable_borrows = vals[static_cast<size_t>(CapProp::MutableBorrows)];
    traits.loan_drop = vals[static_cast<size_t>(CapProp::LoanDrop)];
    traits.share = !decl.not_share && vals[static_cast<size_t>(CapProp::Share)];
    traits.transfer = !decl.not_transfer && vals[static_cast<size_t>(CapProp::Transfer)];
    traits.reload_safe = !decl.not_reload_safe && vals[static_cast<size_t>(CapProp::ReloadSafe)];
    bool plain = !decl.not_copy && !traits.parametric && no_padding &&
                 vals[static_cast<size_t>(CapProp::Plain)];
    if (plain) {
        each_field(instance, [&](const Type& t) { plain = plain && t.caps().plain; });
    }
    if (strict_promises) {
        if (!copy_promise_holds(decl, instance.instance_args)) {
            traits.copyable = false;
        }
        if (!plain_promise_holds(decl, instance.instance_args)) {
            plain = false;
        }
    }
    traits.plain = plain;
    traits.zero_valid = !traits.parametric && vals[static_cast<size_t>(CapProp::ZeroValid)];
    if constexpr (requires { instance.fields; }) {
        apply_instance_overrides(traits, decl);
    }
}

template <typename Instance>
void settle_instance_traits_impl(const Instance& instance, TypeTraits& traits, bool no_padding,
                                 bool strict_promises) {
    const auto& declaration = *instance.instance_of;
    if (declaration.cap_formulas.valid) {
        apply_formula_eval(instance, traits, no_padding, strict_promises);
        return;
    }
    traits.destructor = declaration.destructor != nullptr;
    traits.linear_root = derive_linear_root(instance, declaration.linear);
    bool view;
    if constexpr (requires { instance.fields; }) {
        view = declaration.ref_struct;
        settle_traits_direct(traits, instance, false, no_padding, strict_promises);
        apply_instance_overrides(traits, declaration);
    } else {
        view = declaration.ref_enum;
        traits.enumeration = true;
        settle_traits_direct(traits, instance, false, false, strict_promises);
    }
    if (traits.destructor && !view && !traits.never_drops) {
        traits.released_linear =
            traits.released_linear ||
            std::ranges::any_of(instance.instance_args, &Type::contains_released_linear);
    }
}

// Per-property fixed-point solver structures.
constexpr bool is_universal_prop(CapProp prop) noexcept {
    switch (prop) {
    case CapProp::Copyable:
    case CapProp::Share:
    case CapProp::Transfer:
    case CapProp::ReloadSafe:
    case CapProp::Plain:
    case CapProp::ZeroValid:
        return true;
    default:
        return false;
    }
}

constexpr size_t kSolverProps = kCapPropCount;

bool get_trait_prop(const TypeTraits& t, CapProp prop) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        return t.copyable;
    case CapProp::Cleanup:
        return t.cleanup;
    case CapProp::Results:
        return t.results;
    case CapProp::Linear:
        return t.linear;
    case CapProp::ReleasedLinear:
        return t.released_linear;
    case CapProp::Interior:
        return t.interior;
    case CapProp::Borrows:
        return t.borrows;
    case CapProp::MutableBorrows:
        return t.mutable_borrows;
    case CapProp::LoanDrop:
        return t.loan_drop;
    case CapProp::Share:
        return t.share;
    case CapProp::Transfer:
        return t.transfer;
    case CapProp::ReloadSafe:
        return t.reload_safe;
    case CapProp::Plain:
        return t.plain;
    case CapProp::ZeroValid:
        return t.zero_valid;
    case CapProp::LinearRoot:
        return t.linear_root;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }
    return false;
}

void set_trait_prop(TypeTraits& t, CapProp prop, bool value) noexcept {
    switch (prop) {
    case CapProp::Copyable:
        t.copyable = value;
        return;
    case CapProp::Cleanup:
        t.cleanup = value;
        return;
    case CapProp::Results:
        t.results = value;
        return;
    case CapProp::Linear:
        t.linear = value;
        return;
    case CapProp::ReleasedLinear:
        t.released_linear = value;
        return;
    case CapProp::Interior:
        t.interior = value;
        return;
    case CapProp::Borrows:
        t.borrows = value;
        return;
    case CapProp::MutableBorrows:
        t.mutable_borrows = value;
        return;
    case CapProp::LoanDrop:
        t.loan_drop = value;
        return;
    case CapProp::Share:
        t.share = value;
        return;
    case CapProp::Transfer:
        t.transfer = value;
        return;
    case CapProp::ReloadSafe:
        t.reload_safe = value;
        return;
    case CapProp::Plain:
        t.plain = value;
        return;
    case CapProp::ZeroValid:
        t.zero_valid = value;
        return;
    case CapProp::LinearRoot:
        t.linear_root = value;
        return;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return;
    }
}

template <typename Item> void seed_item(Item& item, bool interior, bool no_padding) {
    auto& traits = *item.type.traits;
    if (item.instance_of) {
        traits.destructor = item.instance_of->destructor != nullptr;
    }
    if constexpr (requires { item.tuple; }) {
        if (item.tuple) {
            traits.borrows = false;
            item.ref_struct = false;
        }
    } else {
        traits.enumeration = true;
    }
    traits.interior_root = traits.interior_root || interior;
    traits.copyable = true;
    traits.cleanup = false;
    traits.linear_root = false;
    traits.linear = false;
    traits.released_linear = false;
    traits.loan_drop = false;
    traits.results = false;
    traits.interior = false;
    traits.mutable_borrows = false;
    traits.share = true;
    traits.transfer = true;
    traits.reload_safe = true;
    if constexpr (requires { item.fields; }) {
        const auto* root = root_decl(item);
        traits.plain = !traits.parametric && !traits.never_drops && !traits.destructor &&
                       !root->c_union && !root->c_opaque && !root->closure && !root->async_fn &&
                       no_padding;
        traits.zero_valid =
            root->c_enum || (!traits.parametric && !traits.never_drops && !traits.destructor &&
                             !root->c_opaque && !root->closure && !root->async_fn);
    } else {
        traits.plain = false;
        traits.zero_valid = false;
    }
}

template <typename Item>
bool evaluate_prop(Item& item, CapProp prop, bool interior, bool no_padding, bool strict_promises) {
    auto& traits = *item.type.traits;
    const auto* root = root_decl(item);
    bool next = false;
    switch (prop) {
    case CapProp::LinearRoot:
        if (item.instance_of) {
            next = derive_linear_root(item, item.instance_of->linear);
        } else {
            next = item.linear;
        }
        break;
    case CapProp::Borrows:
        if constexpr (requires { item.tuple; }) {
            if (item.tuple) {
                next = std::ranges::any_of(item.fields,
                                           [](const Field& f) { return f.type.contains_borrow(); });
                item.ref_struct = next;
            } else {
                next = traits.borrows;
            }
        } else {
            next = traits.borrows;
        }
        break;
    case CapProp::Copyable:
        if constexpr (requires { item.fields; }) {
            if (root->closure_once || root->async_fn) {
                next = false;
                break;
            }
        }
        if (root->not_copy || traits.destructor || traits.linear_root ||
            (strict_promises && root->public_symbol && !is_tuple_decl(*root) &&
             !root->promised_copy && !root->promised_plain)) {
            next = false;
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.copyable(); });
            if (strict_promises && !copy_promise_holds(*root, item.instance_args)) {
                next = false;
            }
        }
        break;
    case CapProp::Cleanup:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = true;
                break;
            }
        }
        if (traits.destructor) {
            next = true;
        } else if (traits.never_drops) {
            next = false;
        } else {
            next = false;
            each_field(item, [&](const Type& t) { next = next || t.needs_cleanup(); });
        }
        break;
    case CapProp::Results:
        each_field(item, [&](const Type& t) { next = next || t.contains_result(); });
        break;
    case CapProp::Linear:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = false;
                break;
            }
        }
        if (traits.linear_root) {
            next = true;
        } else if (traits.never_drops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.contains_linear() && !drop_fn_releases(traits, t));
            });
        }
        break;
    case CapProp::ReleasedLinear:
        if constexpr (requires { item.fields; }) {
            if (root->async_fn) {
                next = true;
                break;
            }
        }
        if (traits.never_drops) {
            next = false;
        } else {
            each_field(item, [&](const Type& t) {
                next = next || (t.contains_linear() && drop_fn_releases(traits, t)) ||
                       t.contains_released_linear();
            });
            if (traits.destructor && !is_view_type(item) && item.instance_of) {
                next = next ||
                       std::ranges::any_of(item.instance_args, &Type::contains_released_linear);
            }
        }
        break;
    case CapProp::Interior:
        next = traits.interior_root || interior;
        each_field(item, [&](const Type& t) { next = next || t.contains_interior_mut(); });
        break;
    case CapProp::MutableBorrows:
        each_field(item, [&](const Type& t) { next = next || t.contains_mutable_borrow(); });
        break;
    case CapProp::LoanDrop:
        if (!traits.never_drops) {
            each_field(item, [&](const Type& t) { next = next || t.drop_reads_loans(); });
        }
        break;
    case CapProp::Share:
        if (root->not_share || traits.interior_root || interior) {
            next = false;
        } else if constexpr (requires { item.async_fn; }) {
            if (root->async_fn) {
                next = async_marker_satisfied(item, CapProp::Share);
            } else if (root->unsafe_share) {
                next = override_satisfied(*root, root->share_needs, item.instance_args);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().share; });
            }
        } else if (root->unsafe_share) {
            next = override_satisfied(*root, root->share_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().share; });
        }
        break;
    case CapProp::Transfer:
        if (root->not_transfer) {
            next = false;
        } else if constexpr (requires { item.async_fn; }) {
            if (root->async_fn) {
                next = async_marker_satisfied(item, CapProp::Transfer);
            } else if (root->unsafe_transfer) {
                next = override_satisfied(*root, root->transfer_needs, item.instance_args);
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().transfer; });
            }
        } else if (root->unsafe_transfer) {
            next = override_satisfied(*root, root->transfer_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().transfer; });
        }
        break;
    case CapProp::ReloadSafe: {
        bool is_closure = false;
        if constexpr (requires { item.fields; }) {
            is_closure = root->closure != nullptr;
        }
        if (root->not_reload_safe || traits.borrows || is_closure) {
            next = false;
        } else if (root->unsafe_reload_safe) {
            next = override_satisfied(*root, root->reload_safe_needs, item.instance_args);
        } else {
            next = true;
            each_field(item, [&](const Type& t) { next = next && t.caps().reload_safe; });
        }
        break;
    }
    case CapProp::Plain:
        if constexpr (requires { item.fields; }) {
            if (root->not_copy || !no_padding || traits.parametric || traits.never_drops ||
                traits.destructor || root->c_union || root->c_opaque || root->closure ||
                root->async_fn ||
                (strict_promises && root->public_symbol && !is_tuple_decl(*root) &&
                 !root->promised_plain)) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().plain; });
                if (strict_promises && !plain_promise_holds(*root, item.instance_args)) {
                    next = false;
                }
            }
        } else {
            next = false;
        }
        break;
    case CapProp::ZeroValid:
        if constexpr (requires { item.fields; }) {
            if (root->c_enum) {
                next = true;
            } else if (traits.parametric || traits.never_drops || traits.destructor ||
                       root->c_opaque || root->closure || root->async_fn) {
                next = false;
            } else {
                next = true;
                each_field(item, [&](const Type& t) { next = next && t.caps().zero_valid; });
            }
        } else {
            next = false;
        }
        break;
    case CapProp::NullableZeroValid:
    case CapProp::Count:
        return false;
    }

    const bool old = get_trait_prop(traits, prop);
    if (old != next) {
        set_trait_prop(traits, prop, next);
        return true;
    }
    return false;
}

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

size_t count_item_components(std::vector<ItemNode>& nodes) {
    const auto order = postorder_readers(nodes);
    std::vector<size_t> queue;
    size_t components = 0;
    for (const size_t root : std::views::reverse(order)) {
        if (nodes[root].component != 0) {
            continue;
        }
        ++components;
        queue.clear();
        nodes[root].component = components;
        queue.push_back(root);
        for (size_t i = 0; i < queue.size(); ++i) {
            for (const size_t input : nodes[queue[i]].inputs) {
                if (nodes[input].component == 0) {
                    nodes[input].component = components;
                    queue.push_back(input);
                }
            }
        }
    }
    return components;
}

constexpr size_t prop_vertex(size_t item_id, CapProp prop) noexcept {
    return item_id * kSolverProps + static_cast<size_t>(prop);
}

// Build shared generic CapFormulas for templates after concrete declarations settle.
void build_template_formulas(const std::vector<std::variant<Structure*, Enumeration*>>& items,
                             const std::unordered_map<const TypeTraits*, size_t>& writers,
                             const std::shared_ptr<CapFormulaGraph>& graph, bool strict_promises) {
    struct TmplInfo {
        size_t entry_id = 0;
        const void* decl_ptr = nullptr;
        bool is_struct = false;
        std::vector<size_t> deps;
        size_t component = 0;
        bool polymorphic_scc = false;
    };
    std::vector<TmplInfo> tmpls;
    std::unordered_map<const void*, size_t> ptr_to_tmpl;
    for (size_t id = 0; id < items.size(); ++id) {
        std::visit(
            [&](auto* item) {
                if (!item->generics.empty() && !item->instance_of) {
                    const size_t ti = tmpls.size();
                    tmpls.push_back({id, item, std::is_same_v<decltype(item), Structure*>, {}});
                    ptr_to_tmpl.emplace(item, ti);
                }
            },
            items[id]);
    }
    if (tmpls.empty()) {
        return;
    }

    auto find_param_index = [](const auto& generics, const Type& t) -> std::optional<uint16_t> {
        if (t.form != Type::Parameter) {
            return std::nullopt;
        }
        for (size_t i = 0; i < generics.size(); ++i) {
            if (generics[i].type == t) {
                return static_cast<uint16_t>(i);
            }
        }
        return std::nullopt;
    };

    // Collect template dependencies (including nested parametric instances inside fields).
    std::vector<ItemNode> tnodes(tmpls.size());
    auto add_edge = [&](size_t from_tmpl, size_t to_tmpl) {
        auto& input = tnodes[from_tmpl];
        if (input.last_reader != to_tmpl) {
            input.last_reader = to_tmpl;
            tnodes[to_tmpl].inputs.push_back(from_tmpl);
            input.readers.push_back(to_tmpl);
        }
    };

    auto collect_type_tmpls = [&](const Type& root_type, size_t reader_ti) {
        std::vector<const Type*> stack{&root_type};
        std::unordered_set<const Type*> seen;
        while (!stack.empty()) {
            const Type* cur = stack.back();
            stack.pop_back();
            if (!cur || !seen.insert(cur).second || cur->pointer() || cur->fn_pointer()) {
                continue;
            }
            if (cur->form == Type::Named && cur->traits) {
                if (const auto wit = writers.find(cur->traits.get()); wit != writers.end()) {
                    std::visit(
                        [&](auto* target) {
                            if (target->instance_of) {
                                if (const auto tit = ptr_to_tmpl.find(target->instance_of);
                                    tit != ptr_to_tmpl.end()) {
                                    add_edge(tit->second, reader_ti);
                                }
                                for (const auto& arg : target->instance_args) {
                                    stack.push_back(&arg);
                                }
                            }
                        },
                        items[wit->second]);
                }
            }
            if (cur->element) {
                stack.push_back(cur->element.get());
            }
            if (cur->error) {
                stack.push_back(cur->error.get());
            }
            if (cur->params) {
                for (const auto& p : *cur->params) {
                    stack.push_back(&p);
                }
            }
        }
    };

    for (size_t ti = 0; ti < tmpls.size(); ++ti) {
        std::visit(
            [&](auto* item) {
                each_field(*item, [&](const Type& f) { collect_type_tmpls(f, ti); });
                if constexpr (requires { item->async_fn; }) {
                    if (item->async_fn) {
                        for (const auto& p : item->async_fn->parameters) {
                            collect_type_tmpls(p.type, ti);
                        }
                    }
                }
            },
            items[tmpls[ti].entry_id]);
    }

    // Kosaraju SCC on templates.
    const auto order = postorder_readers(tnodes);
    std::vector<std::vector<size_t>> sccs;
    std::vector<size_t> queue;
    for (const size_t root : std::views::reverse(order)) {
        if (tnodes[root].component != 0) {
            continue;
        }
        const size_t cid = sccs.size() + 1;
        auto& members = sccs.emplace_back();
        queue.clear();
        tnodes[root].component = cid;
        queue.push_back(root);
        for (size_t i = 0; i < queue.size(); ++i) {
            const size_t cur = queue[i];
            members.push_back(cur);
            tmpls[cur].component = cid;
            for (const size_t inp : tnodes[cur].inputs) {
                if (tnodes[inp].component == 0) {
                    tnodes[inp].component = cid;
                    queue.push_back(inp);
                }
            }
        }
    }

    // Check whether each SCC has any cyclic intra-SCC call with non-identity arguments.
    auto check_cyclic_identity = [&](const std::vector<size_t>& members) -> bool {
        if (members.size() == 1) {
            const size_t ti = members[0];
            bool self_loop = false;
            for (const size_t inp : tnodes[ti].inputs) {
                if (inp == ti) {
                    self_loop = true;
                    break;
                }
            }
            if (!self_loop) {
                return true;
            }
        }
        const size_t cid = tmpls[members[0]].component;
        for (const size_t ti : members) {
            bool ok = true;
            std::visit(
                [&](auto* item) {
                    auto check_type = [&](const Type& root_type) {
                        std::vector<const Type*> stack{&root_type};
                        std::unordered_set<const Type*> seen;
                        while (!stack.empty() && ok) {
                            const Type* cur = stack.back();
                            stack.pop_back();
                            if (!cur || !seen.insert(cur).second) {
                                continue;
                            }
                            if (cur->form == Type::Named && cur->traits) {
                                if (const auto wit = writers.find(cur->traits.get());
                                    wit != writers.end()) {
                                    std::visit(
                                        [&](auto* target) {
                                            if (target->instance_of) {
                                                if (const auto tit =
                                                        ptr_to_tmpl.find(target->instance_of);
                                                    tit != ptr_to_tmpl.end() &&
                                                    tmpls[tit->second].component == cid) {
                                                    if (target->instance_args.size() !=
                                                        item->generics.size()) {
                                                        ok = false;
                                                        return;
                                                    }
                                                    for (size_t k = 0;
                                                         k < target->instance_args.size(); ++k) {
                                                        if (target->instance_args[k].form !=
                                                                Type::Parameter ||
                                                            !(target->instance_args[k] ==
                                                              item->generics[k].type)) {
                                                            ok = false;
                                                            return;
                                                        }
                                                    }
                                                }
                                                for (const auto& arg : target->instance_args) {
                                                    stack.push_back(&arg);
                                                }
                                            }
                                        },
                                        items[wit->second]);
                                }
                            }
                            if (cur->element) {
                                stack.push_back(cur->element.get());
                            }
                            if (cur->error) {
                                stack.push_back(cur->error.get());
                            }
                            if (cur->params) {
                                for (const auto& p : *cur->params) {
                                    stack.push_back(&p);
                                }
                            }
                        }
                    };
                    each_field(*item, [&](const Type& f) { check_type(f); });
                },
                items[tmpls[ti].entry_id]);
            if (!ok) {
                return false;
            }
        }
        return true;
    };

    auto type_mentions_param = [](const Type& root_type) -> bool {
        std::vector<const Type*> stack{&root_type};
        std::unordered_set<const Type*> seen;
        while (!stack.empty()) {
            const Type* cur = stack.back();
            stack.pop_back();
            if (!cur || !seen.insert(cur).second) {
                continue;
            }
            if (cur->form == Type::Parameter || (cur->traits && cur->traits->parametric)) {
                return true;
            }
            if (cur->element) {
                stack.push_back(cur->element.get());
            }
            if (cur->error) {
                stack.push_back(cur->error.get());
            }
            if (cur->params) {
                for (const auto& p : *cur->params) {
                    stack.push_back(&p);
                }
            }
            if (cur->args) {
                for (const auto& a : *cur->args) {
                    stack.push_back(&a.type);
                }
            }
        }
        return false;
    };

    // Helper: construct a formula for `type` & `prop` inside `enclosing_item` (which has
    // `generics`).
    auto build_type_formula =
        [&](auto&& self, const auto& enclosing_item, const Type& type, CapProp prop,
            const std::unordered_map<const void*, const CapFormulas*>& scc_overrides) -> uint32_t {
        switch (cap_leaf_rule(type.form)) {
        case CapLeafRule::Parameter:
            if (const auto idx = find_param_index(enclosing_item.generics, type)) {
                if (prop == CapProp::NullableZeroValid) {
                    return graph->make_param(*idx, CapProp::NullableZeroValid);
                }
                return graph->make_param(*idx, prop);
            }
            return UINT32_MAX;
        case CapLeafRule::RawPointer:
            return prop == CapProp::Copyable || prop == CapProp::NullableZeroValid
                       ? CapFormulaGraph::kTrue
                       : CapFormulaGraph::kFalse;
        case CapLeafRule::FnPointer:
            if (prop == CapProp::Copyable || prop == CapProp::Share || prop == CapProp::Transfer) {
                return CapFormulaGraph::kTrue;
            }
            if (prop == CapProp::NullableZeroValid) {
                return type.c_fn_pointer() ? CapFormulaGraph::kTrue : CapFormulaGraph::kFalse;
            }
            return CapFormulaGraph::kFalse;
        case CapLeafRule::Interface:
            return prop == CapProp::Copyable ? CapFormulaGraph::kTrue : CapFormulaGraph::kFalse;
        case CapLeafRule::SharedRef:
            if (type.element && prop == CapProp::MutableBorrows) {
                return self(self, enclosing_item, *type.element, prop, scc_overrides);
            }
            if (prop == CapProp::Copyable || prop == CapProp::Borrows) {
                return CapFormulaGraph::kTrue;
            }
            if (prop == CapProp::Share || prop == CapProp::Transfer) {
                if (!type.element || type.element->form == Type::Interface) {
                    return CapFormulaGraph::kFalse;
                }
                return self(self, enclosing_item, *type.element, CapProp::Share, scc_overrides);
            }
            return CapFormulaGraph::kFalse;
        case CapLeafRule::MutRef:
            if (prop == CapProp::Borrows || prop == CapProp::MutableBorrows) {
                return CapFormulaGraph::kTrue;
            }
            if (prop == CapProp::Share || prop == CapProp::Transfer) {
                if (!type.element) {
                    return CapFormulaGraph::kFalse;
                }
                if (type.element->form == Type::Interface) {
                    return (prop == CapProp::Transfer && type.element->fn_interface_transfer())
                               ? CapFormulaGraph::kTrue
                               : CapFormulaGraph::kFalse;
                }
                return self(self, enclosing_item, *type.element, prop, scc_overrides);
            }
            return CapFormulaGraph::kFalse;
        case CapLeafRule::Owner:
            if (prop == CapProp::Cleanup) {
                return CapFormulaGraph::kTrue;
            }
            if (prop == CapProp::Copyable || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::kFalse;
            }
            if (prop == CapProp::ReleasedLinear && type.owned_closure()) {
                return CapFormulaGraph::kTrue;
            }
            if (!type.element) {
                return CapFormulaGraph::kFalse;
            }
            if (type.element->form == Type::Interface &&
                (prop == CapProp::Share || prop == CapProp::Transfer ||
                 prop == CapProp::ReloadSafe)) {
                return (prop == CapProp::Transfer && type.element->fn_interface_transfer())
                           ? CapFormulaGraph::kTrue
                           : CapFormulaGraph::kFalse;
            }
            return self(self, enclosing_item, *type.element, prop, scc_overrides);
        case CapLeafRule::Optional:
            if (prop == CapProp::Plain || prop == CapProp::NullableZeroValid || !type.element) {
                return CapFormulaGraph::kFalse;
            }
            return self(self, enclosing_item, *type.element,
                        prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop,
                        scc_overrides);
        case CapLeafRule::Array:
            if (prop == CapProp::NullableZeroValid || !type.element) {
                return CapFormulaGraph::kFalse;
            }
            if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) &&
                type.length == Type::unsized) {
                return CapFormulaGraph::kFalse;
            }
            return self(self, enclosing_item, *type.element, prop, scc_overrides);
        case CapLeafRule::Result:
            if (prop == CapProp::Results) {
                return CapFormulaGraph::kTrue;
            }
            if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::kFalse;
            }
            if (is_universal_prop(prop)) {
                const uint32_t l =
                    type.element ? self(self, enclosing_item, *type.element, prop, scc_overrides)
                                 : CapFormulaGraph::kTrue;
                const uint32_t r =
                    type.error ? self(self, enclosing_item, *type.error, prop, scc_overrides)
                               : CapFormulaGraph::kTrue;
                if (l == UINT32_MAX || r == UINT32_MAX) {
                    return UINT32_MAX;
                }
                return graph->make_and(l, r);
            } else {
                const uint32_t l =
                    type.element ? self(self, enclosing_item, *type.element, prop, scc_overrides)
                                 : CapFormulaGraph::kFalse;
                const uint32_t r =
                    type.error ? self(self, enclosing_item, *type.error, prop, scc_overrides)
                               : CapFormulaGraph::kFalse;
                if (l == UINT32_MAX || r == UINT32_MAX) {
                    return UINT32_MAX;
                }
                return graph->make_or(l, r);
            }
        case CapLeafRule::Tuple:
            if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid || prop == CapProp::LoanDrop || !type.params) {
                return CapFormulaGraph::kFalse;
            }
            if (is_universal_prop(prop)) {
                uint32_t acc = CapFormulaGraph::kTrue;
                for (const auto& p : *type.params) {
                    const uint32_t sub = self(self, enclosing_item, p, prop, scc_overrides);
                    if (sub == UINT32_MAX) {
                        return UINT32_MAX;
                    }
                    acc = graph->make_and(acc, sub);
                }
                return acc;
            } else {
                uint32_t acc = CapFormulaGraph::kFalse;
                for (const auto& p : *type.params) {
                    const uint32_t sub = self(self, enclosing_item, p, prop, scc_overrides);
                    if (sub == UINT32_MAX) {
                        return UINT32_MAX;
                    }
                    acc = graph->make_or(acc, sub);
                }
                return acc;
            }
        case CapLeafRule::Nominal: {
            if (prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::kFalse;
            }
            if (type.traits) {
                if (const auto wit = writers.find(type.traits.get()); wit != writers.end()) {
                    uint32_t out = CapFormulaGraph::kFalse;
                    bool handled = false;
                    bool aborted = false;
                    std::visit(
                        [&](auto* target) {
                            if (target->instance_of) {
                                const CapFormulas* tf = nullptr;
                                if (const auto ov = scc_overrides.find(target->instance_of);
                                    ov != scc_overrides.end()) {
                                    tf = ov->second;
                                } else if (target->instance_of->cap_formulas.valid) {
                                    tf = &target->instance_of->cap_formulas;
                                }
                                if (tf && tf->valid && tf->graph) {
                                    handled = true;
                                    const size_t n_args = target->instance_args.size();
                                    std::vector<std::array<uint32_t, kCapPropCount>> arg_f(n_args);
                                    std::vector<uint32_t> arg_is_opt(n_args,
                                                                     CapFormulaGraph::kFalse);
                                    std::vector<uint32_t> arg_not_opt(n_args,
                                                                      CapFormulaGraph::kTrue);
                                    for (size_t i = 0; i < n_args; ++i) {
                                        const auto& arg = target->instance_args[i];
                                        for (size_t cp = 0; cp < kCapPropCount; ++cp) {
                                            const uint32_t sub =
                                                self(self, enclosing_item, arg,
                                                     static_cast<CapProp>(cp), scc_overrides);
                                            if (sub == UINT32_MAX) {
                                                aborted = true;
                                                return;
                                            }
                                            arg_f[i][cp] = sub;
                                        }
                                        if (arg.form == Type::Optional) {
                                            arg_is_opt[i] = CapFormulaGraph::kTrue;
                                            arg_not_opt[i] = CapFormulaGraph::kFalse;
                                        } else if (const auto pidx = find_param_index(
                                                       enclosing_item.generics, arg)) {
                                            arg_is_opt[i] = graph->make_param_opt(*pidx, true);
                                            arg_not_opt[i] = graph->make_param_opt(*pidx, false);
                                        }
                                    }
                                    std::unordered_map<uint32_t, uint32_t> memo;
                                    out = graph->substitute(*tf->graph,
                                                            tf->props[static_cast<size_t>(prop)],
                                                            arg_f, arg_is_opt, arg_not_opt, memo);
                                    if (prop == CapProp::LoanDrop &&
                                        target->instance_of->destructor != nullptr) {
                                        const uint32_t target_borrows = graph->substitute(
                                            *tf->graph,
                                            tf->props[static_cast<size_t>(CapProp::Borrows)], arg_f,
                                            arg_is_opt, arg_not_opt, memo);
                                        out = graph->make_or(out, target_borrows);
                                    }
                                }
                            }
                        },
                        items[wit->second]);
                    if (aborted) {
                        return UINT32_MAX;
                    }
                    if (handled) {
                        return out;
                    }
                }
            }
            if (type_mentions_param(type)) {
                return UINT32_MAX;
            }
            return Caps::of(type).get(prop) ? CapFormulaGraph::kTrue : CapFormulaGraph::kFalse;
        }
        }
        return CapFormulaGraph::kFalse;
    };

    auto eval_template_prop =
        [&](const auto& item, CapProp prop, const std::array<uint32_t, kCapPropCount>& cur_props,
            const std::unordered_map<const void*, const CapFormulas*>& scc_overrides) -> uint32_t {
        const auto* traits_ptr = item.type.traits.get();
        const bool is_enum = !std::is_same_v<std::decay_t<decltype(item)>, Structure>;
        bool is_closure = false;
        bool is_async = false;
        bool is_c_union = false;
        bool is_c_opaque = false;
        bool is_c_enum = false;
        if constexpr (requires { item.fields; }) {
            is_closure = item.closure != nullptr;
            is_async = item.async_fn != nullptr;
            is_c_union = item.c_union;
            is_c_opaque = item.c_opaque;
            is_c_enum = item.c_enum;
        }
        bool aborted = false;
        const auto bf = [&](const Type& t, CapProp p) -> uint32_t {
            if (aborted) {
                return UINT32_MAX;
            }
            const uint32_t r = build_type_formula(build_type_formula, item, t, p, scc_overrides);
            if (r == UINT32_MAX) {
                aborted = true;
            }
            return r;
        };
        const auto combine_and = [&](uint32_t acc, const Type& f, CapProp p) -> uint32_t {
            const uint32_t sub = bf(f, p);
            return sub == UINT32_MAX ? UINT32_MAX : graph->make_and(acc, sub);
        };
        const auto combine_or = [&](uint32_t acc, const Type& f, CapProp p) -> uint32_t {
            const uint32_t sub = bf(f, p);
            return sub == UINT32_MAX ? UINT32_MAX : graph->make_or(acc, sub);
        };
        const auto override_formula = [&](const std::vector<uint8_t>& needs) -> uint32_t {
            static constexpr std::pair<CapProp, uint8_t> table[] = {
                {CapProp::Share, marker_need_share},
                {CapProp::Transfer, marker_need_transfer},
                {CapProp::ReloadSafe, marker_need_reload_safe},
                {CapProp::Copyable, marker_need_copy},
                {CapProp::Plain, marker_need_plain},
            };
            uint32_t acc = CapFormulaGraph::kTrue;
            for (size_t i = 0; i < needs.size() && i < item.generics.size(); ++i) {
                for (const auto& [req_prop, bit] : table) {
                    if (needs[i] & bit) {
                        acc = graph->make_and(
                            acc, graph->make_param(static_cast<uint16_t>(i), req_prop));
                    }
                }
            }
            return acc;
        };

        switch (prop) {
        case CapProp::NullableZeroValid:
        case CapProp::Count:
            return CapFormulaGraph::kFalse;
        case CapProp::LinearRoot:
            if (item.linear) {
                return CapFormulaGraph::kTrue;
            }
            if (is_view_type(item) || is_meta_descriptor(item) || traits_ptr->never_drops ||
                is_closure || is_async) {
                return CapFormulaGraph::kFalse;
            } else {
                uint32_t acc = CapFormulaGraph::kFalse;
                for (size_t i = 0; i < item.generics.size(); ++i) {
                    if (item.generics[i].linear) {
                        acc = graph->make_or(
                            acc, graph->make_param(static_cast<uint16_t>(i), CapProp::Linear));
                    }
                }
                return acc;
            }
        case CapProp::Borrows:
            return traits_ptr->borrows ? CapFormulaGraph::kTrue : CapFormulaGraph::kFalse;
        case CapProp::Copyable: {
            if constexpr (requires { item.closure_once; }) {
                if (item.closure_once || item.async_fn) {
                    return CapFormulaGraph::kFalse;
                }
            }
            const bool has_copy_promise = item.promised_copy || item.promised_plain;
            if (item.not_copy || traits_ptr->destructor ||
                (strict_promises && item.public_symbol && !is_tuple_decl(item) &&
                 !has_copy_promise)) {
                return CapFormulaGraph::kFalse;
            }
            const uint32_t lr = cur_props[static_cast<size_t>(CapProp::LinearRoot)];
            if (lr == CapFormulaGraph::kTrue) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            if (!item.linear && !is_view_type(item) && !is_meta_descriptor(item) &&
                !traits_ptr->never_drops && !is_closure && !is_async) {
                for (size_t i = 0; i < item.generics.size(); ++i) {
                    if (item.generics[i].linear) {
                        acc = graph->make_and(
                            acc, graph->make_param_not_linear(static_cast<uint16_t>(i)));
                    }
                }
            }
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Copyable); });
            if (aborted) {
                return UINT32_MAX;
            }
            if (strict_promises && item.public_symbol && !is_tuple_decl(item)) {
                const auto& effective_copy_needs =
                    item.promised_copy ? item.copy_needs : item.plain_needs;
                if (!effective_copy_needs.empty()) {
                    acc = graph->make_and(acc, override_formula(effective_copy_needs));
                }
            }
            return acc;
        }
        case CapProp::Cleanup: {
            if (is_async) {
                return CapFormulaGraph::kTrue;
            }
            if (traits_ptr->destructor) {
                return CapFormulaGraph::kTrue;
            }
            if (traits_ptr->never_drops) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Cleanup); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Results: {
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Results); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Linear: {
            if (is_async) {
                return CapFormulaGraph::kFalse;
            }
            if (traits_ptr->never_drops) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = cur_props[static_cast<size_t>(CapProp::LinearRoot)];
            each_field(item, [&](const Type& f) {
                if (aborted || drop_fn_releases(*traits_ptr, f)) {
                    return;
                }
                uint32_t fl = bf(f, CapProp::Linear);
                if (aborted) {
                    return;
                }
                if (traits_ptr->destructor && !is_enum) {
                    if (const auto pidx = find_param_index(item.generics, f)) {
                        fl = graph->make_and(fl, graph->make_param_opt(*pidx, false));
                    }
                }
                acc = graph->make_or(acc, fl);
            });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReleasedLinear: {
            if (is_async) {
                return CapFormulaGraph::kTrue;
            }
            if (traits_ptr->never_drops) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item, [&](const Type& f) {
                if (aborted) {
                    return;
                }
                acc = combine_or(acc, f, CapProp::ReleasedLinear);
                if (aborted) {
                    return;
                }
                if (drop_fn_releases(*traits_ptr, f)) {
                    acc = combine_or(acc, f, CapProp::Linear);
                } else if (traits_ptr->destructor && !is_enum) {
                    if (const auto pidx = find_param_index(item.generics, f)) {
                        const uint32_t fl = bf(f, CapProp::Linear);
                        if (!aborted) {
                            acc = graph->make_or(
                                acc, graph->make_and(fl, graph->make_param_opt(*pidx, true)));
                        }
                    }
                }
            });
            if (aborted) {
                return UINT32_MAX;
            }
            if (traits_ptr->destructor && !is_view_type(item)) {
                for (size_t i = 0; i < item.generics.size(); ++i) {
                    acc = graph->make_or(
                        acc, graph->make_param(static_cast<uint16_t>(i), CapProp::ReleasedLinear));
                }
            }
            return acc;
        }
        case CapProp::Interior: {
            if (traits_ptr->interior_root) {
                return CapFormulaGraph::kTrue;
            }
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Interior); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::MutableBorrows: {
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item,
                       [&](const Type& f) { acc = combine_or(acc, f, CapProp::MutableBorrows); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::LoanDrop: {
            if (traits_ptr->never_drops) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kFalse;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::LoanDrop); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Share: {
            if (item.not_share || traits_ptr->interior_root) {
                return CapFormulaGraph::kFalse;
            }
            if constexpr (requires { item.async_fn; }) {
                if (item.async_fn) {
                    const auto policy = task_policy_of(*item.async_fn);
                    if (policy == "local" || policy == "no_share") {
                        return CapFormulaGraph::kFalse;
                    }
                    uint32_t acc = CapFormulaGraph::kTrue;
                    for (const auto& p : item.async_fn->parameters) {
                        acc = combine_and(acc, p.type, CapProp::Share);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.unsafe_share) {
                return override_formula(item.share_needs);
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Share); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Transfer: {
            if (item.not_transfer) {
                return CapFormulaGraph::kFalse;
            }
            if constexpr (requires { item.async_fn; }) {
                if (item.async_fn) {
                    const auto policy = task_policy_of(*item.async_fn);
                    if (policy == "local") {
                        return CapFormulaGraph::kFalse;
                    }
                    uint32_t acc = CapFormulaGraph::kTrue;
                    for (const auto& p : item.async_fn->parameters) {
                        acc = combine_and(acc, p.type, CapProp::Transfer);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.unsafe_transfer) {
                return override_formula(item.transfer_needs);
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Transfer); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReloadSafe: {
            if (item.not_reload_safe || traits_ptr->borrows || is_closure) {
                return CapFormulaGraph::kFalse;
            }
            if (item.unsafe_reload_safe) {
                return override_formula(item.reload_safe_needs);
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            each_field(item,
                       [&](const Type& f) { acc = combine_and(acc, f, CapProp::ReloadSafe); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Plain: {
            if (item.not_copy || is_enum || traits_ptr->never_drops || traits_ptr->destructor ||
                is_c_union || is_c_opaque || is_closure || is_async ||
                (strict_promises && item.public_symbol && !is_tuple_decl(item) &&
                 !item.promised_plain)) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Plain); });
            if (aborted) {
                return UINT32_MAX;
            }
            if (strict_promises && item.public_symbol && !is_tuple_decl(item) &&
                !item.plain_needs.empty()) {
                acc = graph->make_and(acc, override_formula(item.plain_needs));
            }
            return acc;
        }
        case CapProp::ZeroValid: {
            if (is_enum) {
                return CapFormulaGraph::kFalse;
            }
            if (is_c_enum) {
                return CapFormulaGraph::kTrue;
            }
            if (traits_ptr->never_drops || traits_ptr->destructor || is_c_opaque || is_closure ||
                is_async) {
                return CapFormulaGraph::kFalse;
            }
            uint32_t acc = CapFormulaGraph::kTrue;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::ZeroValid); });
            return aborted ? UINT32_MAX : acc;
        }
        }
        return CapFormulaGraph::kFalse;
    };

    for (const auto& members : sccs) {
        if (!check_cyclic_identity(members)) {
            continue;
        }
        std::vector<CapFormulas> working(members.size());
        std::unordered_map<const void*, const CapFormulas*> scc_overrides;
        scc_overrides.reserve(members.size());
        for (size_t mi = 0; mi < members.size(); ++mi) {
            working[mi].valid = true;
            working[mi].graph = graph;
            for (size_t p = 0; p < kCapPropCount; ++p) {
                working[mi].props[p] = is_universal_prop(static_cast<CapProp>(p))
                                           ? CapFormulaGraph::kTrue
                                           : CapFormulaGraph::kFalse;
            }
            scc_overrides.emplace(tmpls[members[mi]].decl_ptr, &working[mi]);
        }
        bool ok = true;
        bool changed = true;
        for (size_t iter = 0; changed && iter < 128; ++iter) {
            changed = false;
            for (size_t mi = 0; mi < members.size(); ++mi) {
                const auto& tmpl = tmpls[members[mi]];
                std::visit(
                    [&](auto* item) {
                        std::array<uint32_t, kCapPropCount> next = working[mi].props;
                        // Evaluate LinearRoot first, then remaining props.
                        const auto update_p = [&](CapProp prop) {
                            const uint32_t f = eval_template_prop(*item, prop, next, scc_overrides);
                            if (f == UINT32_MAX) {
                                ok = false;
                                return;
                            }
                            const size_t idx = static_cast<size_t>(prop);
                            if (next[idx] != f) {
                                next[idx] = f;
                                changed = true;
                            }
                        };
                        update_p(CapProp::LinearRoot);
                        if (!ok) {
                            return;
                        }
                        for (size_t p = 0; p < kCapPropCount; ++p) {
                            const auto prop = static_cast<CapProp>(p);
                            if (prop != CapProp::LinearRoot && prop != CapProp::NullableZeroValid) {
                                update_p(prop);
                                if (!ok) {
                                    return;
                                }
                            }
                        }
                        working[mi].props = next;
                    },
                    items[tmpl.entry_id]);
                if (!ok) {
                    break;
                }
            }
        }
        if (ok && !changed) {
            for (size_t mi = 0; mi < members.size(); ++mi) {
                std::visit([&](auto* item) { item->cap_formulas = working[mi]; },
                           items[tmpls[members[mi]].entry_id]);
            }
        }
    }
}
bool type_holds_structural_marker(const Type& root_type, CapProp prop,
                                  const std::vector<GenericParam>& generics,
                                  const std::vector<uint8_t>& needs, std::string_view self_name) {
    struct Entry {
        const Type* type;
        CapProp prop;
    };
    std::vector<Entry> stack{{&root_type, prop}};
    std::unordered_set<const Type*> seen_share, seen_transfer, seen_reload;
    const auto bit = prop == CapProp::Share      ? marker_need_share
                     : prop == CapProp::Transfer ? marker_need_transfer
                                                 : marker_need_reload_safe;
    while (!stack.empty()) {
        const auto [t, cur_prop] = stack.back();
        stack.pop_back();
        if (!t) {
            return false;
        }
        auto& seen = cur_prop == CapProp::Share      ? seen_share
                     : cur_prop == CapProp::Transfer ? seen_transfer
                                                     : seen_reload;
        if (!seen.insert(t).second) {
            continue;
        }
        switch (cap_leaf_rule(t->form)) {
        case CapLeafRule::Parameter: {
            bool ok = false;
            const auto b = cur_prop == CapProp::Share      ? marker_need_share
                           : cur_prop == CapProp::Transfer ? marker_need_transfer
                                                           : marker_need_reload_safe;
            for (size_t i = 0; i < generics.size() && i < needs.size(); ++i) {
                if (generics[i].name == t->name.str()) {
                    ok = (needs[i] & b) != 0;
                    break;
                }
            }
            if (!ok) {
                return false;
            }
            break;
        }
        case CapLeafRule::RawPointer:
        case CapLeafRule::Interface:
            return false;
        case CapLeafRule::FnPointer:
            if (cur_prop == CapProp::ReloadSafe) {
                return false;
            }
            break;
        case CapLeafRule::SharedRef:
            if (cur_prop == CapProp::ReloadSafe || !t->element ||
                t->element->form == Type::Interface) {
                return false;
            }
            stack.push_back({t->element.get(), CapProp::Share});
            break;
        case CapLeafRule::MutRef:
            if (cur_prop == CapProp::ReloadSafe || !t->element) {
                return false;
            }
            if (t->element->form == Type::Interface) {
                if (cur_prop == CapProp::Transfer && t->element->fn_interface_transfer()) {
                    return true;
                }
                return false;
            }
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Owner:
            if (!t->element || (t->element->form == Type::Interface &&
                                (cur_prop == CapProp::Share || cur_prop == CapProp::Transfer ||
                                 cur_prop == CapProp::ReloadSafe))) {
                return t->element && cur_prop == CapProp::Transfer &&
                       t->element->fn_interface_transfer();
            }
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Optional:
        case CapLeafRule::Array:
            stack.push_back({t->element.get(), cur_prop});
            break;
        case CapLeafRule::Result:
            stack.push_back({t->element.get(), cur_prop});
            stack.push_back({t->error.get(), cur_prop});
            break;
        case CapLeafRule::Tuple:
            if (!t->params) {
                return false;
            }
            for (const auto& p : *t->params) {
                stack.push_back({&p, cur_prop});
            }
            break;
        case CapLeafRule::Nominal:
            if (t->name == self_name) {
                break;
            }
            if (t->traits && t->traits->parametric) {
                const std::string& nm = t->name.str();
                const auto is_identity_self_inst = [&]() {
                    if (generics.empty() || nm.size() <= self_name.size() + 2 ||
                        !nm.starts_with(self_name) || nm[self_name.size()] != '<' ||
                        nm.back() != '>') {
                        return false;
                    }
                    const std::string_view inside = std::string_view{nm}.substr(
                        self_name.size() + 1, nm.size() - self_name.size() - 2);
                    std::string cleaned;
                    cleaned.reserve(inside.size());
                    for (size_t i = 0; i < inside.size();) {
                        if (i + 1 < inside.size() && inside[i] == '@' && inside[i + 1] == '{') {
                            const size_t close = inside.find('}', i + 2);
                            if (close == std::string_view::npos) {
                                return false;
                            }
                            i = close + 1;
                            continue;
                        }
                        cleaned.push_back(inside[i++]);
                    }
                    std::string expected;
                    for (size_t i = 0; i < generics.size(); ++i) {
                        if (i) {
                            expected += ", ";
                        }
                        expected += generics[i].name;
                    }
                    return cleaned == expected;
                };
                if (is_identity_self_inst()) {
                    break;
                }
                return false;
            }
            if (!t->caps().get(cur_prop)) {
                return false;
            }
            break;
        }
    }
    (void)bit;
    return true;
}

template <typename Item> bool marker_override_is_redundant_impl(const Item& item, CapProp prop) {
    const std::vector<uint8_t>* needs = nullptr;
    if (prop == CapProp::Share) {
        if (!item.unsafe_share || item.not_share) {
            return false;
        }
        needs = &item.share_needs;
    } else if (prop == CapProp::Transfer) {
        if (!item.unsafe_transfer || item.not_transfer) {
            return false;
        }
        needs = &item.transfer_needs;
    } else if (prop == CapProp::ReloadSafe) {
        if (!item.unsafe_reload_safe || item.not_reload_safe) {
            return false;
        }
        needs = &item.reload_safe_needs;
    } else {
        return false;
    }
    if (item.type.traits && item.type.traits->interior_root && prop == CapProp::Share) {
        return false;
    }
    if constexpr (requires { item.async_fn; }) {
        if (item.async_fn) {
            return false;
        }
        if (prop == CapProp::ReloadSafe &&
            ((item.type.traits && item.type.traits->borrows) || item.ref_struct || item.closure)) {
            return false;
        }
    } else {
        if (prop == CapProp::ReloadSafe &&
            ((item.type.traits && item.type.traits->borrows) || item.ref_enum)) {
            return false;
        }
    }
    bool ok = true;
    each_field(item, [&](const Type& f) {
        if (ok &&
            !type_holds_structural_marker(f, prop, item.generics, *needs, item.type.name.str())) {
            ok = false;
        }
    });
    return ok;
}
} // namespace

bool instance_linear_root(const Structure& instance, bool declared_linear) {
    return derive_linear_root(instance, declared_linear);
}

void settle_instance_traits(Structure& instance, bool no_padding, bool strict_promises) {
    settle_instance_traits_impl(instance, *instance.type.traits, no_padding, strict_promises);
}

void settle_instance_traits(Enumeration& instance, bool strict_promises) {
    settle_instance_traits_impl(instance, *instance.type.traits, false, strict_promises);
}

void settle_fields(Structure& structure, bool no_padding, bool strict_promises) {
    settle_traits_direct(*structure.type.traits, structure, false, no_padding, strict_promises);
    apply_instance_overrides(*structure.type.traits, structure);
}

bool marker_override_is_redundant(const Structure& item, CapProp prop) {
    return marker_override_is_redundant_impl(item, prop);
}

bool marker_override_is_redundant(const Enumeration& item, CapProp prop) {
    return marker_override_is_redundant_impl(item, prop);
}

bool strict_capability_promises_enabled() {
    return true;
}

bool preview_capability_promises_enabled() {
    const auto val = AgniEnv("PREVIEW_CAPABILITY_PROMISES");
    return val && (*val == "1" || *val == "on" || *val == "true");
}

void CapabilityGraph::add(Structure& structure, bool interior, bool no_padding) {
    entries.push_back({&structure, interior, no_padding});
}

void CapabilityGraph::add(Enumeration& enumeration) {
    entries.push_back({&enumeration, false, false});
}

CapabilityGraph::Work CapabilityGraph::settle() const {
    Work work;
    work.nodes = entries.size();
    work.prop_nodes = entries.size() * kSolverProps;
    if (entries.empty()) {
        return work;
    }

    std::unordered_map<const TypeTraits*, size_t> writers;
    writers.reserve(entries.size());
    for (size_t id = 0; id < entries.size(); ++id) {
        const auto& entry = entries[id];
        std::visit(
            [&](auto* item) {
                const auto inserted = writers.emplace(item->type.traits.get(), id).second;
                assert(inserted);
                (void)inserted;
                seed_item(*item, entry.interior, entry.no_padding);
            },
            entry.item);
    }

    std::vector<PropNode> pnodes(work.prop_nodes);
    std::vector<ItemNode> inodes(work.nodes);
    auto add_prop_edge = [&](size_t from_v, size_t to_v) {
        if (from_v == to_v) {
            return;
        }
        auto& inp = pnodes[from_v];
        if (inp.last_reader != to_v) {
            inp.last_reader = to_v;
            pnodes[to_v].inputs.push_back(from_v);
            inp.readers.push_back(to_v);
            ++work.prop_edges;
        }
        const size_t from_item = from_v / kSolverProps;
        const size_t to_item = to_v / kSolverProps;
        if (from_item != to_item) {
            auto& i_inp = inodes[from_item];
            if (i_inp.last_reader != to_item) {
                i_inp.last_reader = to_item;
                inodes[to_item].inputs.push_back(from_item);
                i_inp.readers.push_back(to_item);
                ++work.edges;
            }
        }
    };

    auto add_type_edges = [&](const Type& type, size_t reader_id, CapProp reader_prop,
                              CapProp query_prop) {
        const size_t to_v = prop_vertex(reader_id, reader_prop);
        walk_type_prop(
            type, query_prop,
            [&](const Type& nominal, CapProp target_prop) {
                if (!nominal.traits) {
                    return;
                }
                const auto wit = writers.find(nominal.traits.get());
                if (wit == writers.end()) {
                    return;
                }
                if (target_prop == CapProp::LoanDrop) {
                    add_prop_edge(prop_vertex(wit->second, CapProp::Borrows), to_v);
                    add_prop_edge(prop_vertex(wit->second, CapProp::LoanDrop), to_v);
                } else if (target_prop != CapProp::NullableZeroValid) {
                    add_prop_edge(prop_vertex(wit->second, target_prop), to_v);
                }
            },
            [](const Type&, CapProp) {});
    };

    for (size_t id = 0; id < entries.size(); ++id) {
        std::visit(
            [&](auto* item) {
                const auto* root = root_decl(*item);
                const auto& traits = *item->type.traits;

                // Intra-item property dependencies.
                add_prop_edge(prop_vertex(id, CapProp::LinearRoot),
                              prop_vertex(id, CapProp::Linear));
                add_prop_edge(prop_vertex(id, CapProp::LinearRoot),
                              prop_vertex(id, CapProp::Copyable));
                if constexpr (requires { item->tuple; }) {
                    if (item->tuple) {
                        add_prop_edge(prop_vertex(id, CapProp::Borrows),
                                      prop_vertex(id, CapProp::ReloadSafe));
                        each_field(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Borrows, CapProp::Borrows);
                        });
                    }
                }

                // LinearRoot & ReleasedLinear instance_args edges.
                if (item->instance_of) {
                    const auto& declared = item->instance_of->generics;
                    for (size_t i = 0; i < declared.size() && i < item->instance_args.size(); ++i) {
                        if (declared[i].linear) {
                            add_type_edges(item->instance_args[i], id, CapProp::LinearRoot,
                                           CapProp::Linear);
                        }
                        if (traits.destructor && !is_view_type(*item) && !traits.never_drops) {
                            add_type_edges(item->instance_args[i], id, CapProp::ReleasedLinear,
                                           CapProp::ReleasedLinear);
                        }
                    }
                }

                // Field edges per property.
                each_field(*item, [&](const Type& f) {
                    add_type_edges(f, id, CapProp::Copyable, CapProp::Copyable);
                    if (!traits.never_drops) {
                        add_type_edges(f, id, CapProp::Cleanup, CapProp::Cleanup);
                        if (drop_fn_releases(traits, f)) {
                            add_type_edges(f, id, CapProp::ReleasedLinear, CapProp::Linear);
                        } else {
                            add_type_edges(f, id, CapProp::Linear, CapProp::Linear);
                        }
                        add_type_edges(f, id, CapProp::ReleasedLinear, CapProp::ReleasedLinear);
                        add_type_edges(f, id, CapProp::LoanDrop, CapProp::LoanDrop);
                    }
                    add_type_edges(f, id, CapProp::Results, CapProp::Results);
                    add_type_edges(f, id, CapProp::Interior, CapProp::Interior);
                    add_type_edges(f, id, CapProp::MutableBorrows, CapProp::MutableBorrows);
                    add_type_edges(f, id, CapProp::Plain, CapProp::Plain);
                    add_type_edges(f, id, CapProp::ZeroValid, CapProp::ZeroValid);
                });

                // Marker edges (Share, Transfer, ReloadSafe).
                auto add_override_edges = [&](CapProp reader_prop,
                                              const std::vector<uint8_t>& needs) {
                    static constexpr std::pair<CapProp, uint8_t> table[] = {
                        {CapProp::Share, marker_need_share},
                        {CapProp::Transfer, marker_need_transfer},
                        {CapProp::ReloadSafe, marker_need_reload_safe},
                        {CapProp::Copyable, marker_need_copy},
                        {CapProp::Plain, marker_need_plain},
                    };
                    for (size_t i = 0; i < needs.size() && i < item->instance_args.size(); ++i) {
                        for (const auto& [req_prop, bit] : table) {
                            if (needs[i] & bit) {
                                add_type_edges(item->instance_args[i], id, reader_prop, req_prop);
                            }
                        }
                    }
                };
                if (strict_promises && root->public_symbol && !is_tuple_decl(*root) &&
                    item->instance_of) {
                    if (root->promised_copy && !root->copy_needs.empty()) {
                        add_override_edges(CapProp::Copyable, root->copy_needs);
                    } else if (!root->promised_copy && root->promised_plain &&
                               !root->plain_needs.empty()) {
                        add_override_edges(CapProp::Copyable, root->plain_needs);
                    }
                    if (root->promised_plain && !root->plain_needs.empty()) {
                        add_override_edges(CapProp::Plain, root->plain_needs);
                    }
                }

                if constexpr (requires { item->async_fn; }) {
                    if (root->async_fn) {
                        for (size_t i = 0; i < root->async_fn->parameters.size(); ++i) {
                            const Type* pt = &root->async_fn->parameters[i].type;
                            if (item->instance_of) {
                                if (!item->async_slots.empty() && i >= item->async_slots.size()) {
                                    continue;
                                }
                                const size_t idx =
                                    item->async_slots.empty() ? i : item->async_slots[i].value;
                                if (idx < item->fields.size()) {
                                    pt = &item->fields[idx].type;
                                }
                            }
                            add_type_edges(*pt, id, CapProp::Share, CapProp::Share);
                            add_type_edges(*pt, id, CapProp::Transfer, CapProp::Transfer);
                        }
                    } else {
                        if (root->unsafe_share) {
                            add_override_edges(CapProp::Share, root->share_needs);
                        } else {
                            each_field(*item, [&](const Type& f) {
                                add_type_edges(f, id, CapProp::Share, CapProp::Share);
                            });
                        }
                        if (root->unsafe_transfer) {
                            add_override_edges(CapProp::Transfer, root->transfer_needs);
                        } else {
                            each_field(*item, [&](const Type& f) {
                                add_type_edges(f, id, CapProp::Transfer, CapProp::Transfer);
                            });
                        }
                    }
                } else {
                    if (root->unsafe_share) {
                        add_override_edges(CapProp::Share, root->share_needs);
                    } else {
                        each_field(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Share, CapProp::Share);
                        });
                    }
                    if (root->unsafe_transfer) {
                        add_override_edges(CapProp::Transfer, root->transfer_needs);
                    } else {
                        each_field(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Transfer, CapProp::Transfer);
                        });
                    }
                }

                if (root->unsafe_reload_safe) {
                    add_override_edges(CapProp::ReloadSafe, root->reload_safe_needs);
                } else {
                    each_field(*item, [&](const Type& f) {
                        add_type_edges(f, id, CapProp::ReloadSafe, CapProp::ReloadSafe);
                    });
                }
            },
            entries[id].item);
    }

    work.components = count_item_components(inodes);

    const auto p_order = postorder_readers(pnodes);
    struct QueueEntry {
        size_t v = 0;
        size_t wave = 0;
    };
    std::vector<QueueEntry> queue;
    std::vector<size_t> item_last_wave(entries.size(), SIZE_MAX);
    size_t next_wave = 0;

    for (const size_t root_v : std::views::reverse(p_order)) {
        if (pnodes[root_v].component != 0) {
            continue;
        }
        ++work.prop_components;
        const size_t base_wave = next_wave;
        size_t max_wave = base_wave;
        auto enqueue = [&](size_t v, size_t w) {
            pnodes[v].component = work.prop_components;
            pnodes[v].queued = true;
            queue.push_back({v, w});
            if (w > max_wave) {
                max_wave = w;
            }
        };
        queue.clear();
        enqueue(root_v, base_wave);
        for (size_t i = 0; i < queue.size(); ++i) {
            for (const size_t inp : pnodes[queue[i].v].inputs) {
                if (pnodes[inp].component == 0) {
                    enqueue(inp, base_wave);
                }
            }
        }
        // Within an SCC, group item evaluation waves across inter-item edges so
        // acyclic passes count 1 evaluation/item and intra-item prop updates stay in the same wave.
        for (size_t i = 0; i < queue.size(); ++i) {
            const auto [v, w] = queue[i];
            pnodes[v].queued = false;
            const size_t id = v / kSolverProps;
            const CapProp prop = static_cast<CapProp>(v % kSolverProps);
            if (prop == CapProp::NullableZeroValid) {
                continue;
            }
            ++work.prop_evaluations;
            if (w == base_wave) {
                if (item_last_wave[id] == SIZE_MAX) {
                    item_last_wave[id] = w;
                    ++work.evaluations;
                }
            } else if (item_last_wave[id] != w) {
                item_last_wave[id] = w;
                ++work.evaluations;
            }
            const auto& entry = entries[id];
            const bool changed = std::visit(
                [&](auto* item) {
                    return evaluate_prop(*item, prop, entry.interior, entry.no_padding,
                                         strict_promises);
                },
                entry.item);
            if (changed) {
                for (const size_t reader : pnodes[v].readers) {
                    if (pnodes[reader].component == work.prop_components &&
                        !pnodes[reader].queued) {
                        const size_t rw = (reader / kSolverProps == id) ? w : (w + 1);
                        enqueue(reader, rw);
                    }
                }
            }
        }
        next_wave = max_wave + 1;
    }

    if (formula_graph) {
        std::vector<std::variant<Structure*, Enumeration*>> items;
        items.reserve(entries.size());
        for (const auto& e : entries) {
            items.push_back(e.item);
        }
        build_template_formulas(items, writers, formula_graph, strict_promises);
        work.formula_nodes = formula_graph->nodes.size();
        work.formula_edges = formula_graph->unique_edges();
    }

    return work;
}
} // namespace crux
