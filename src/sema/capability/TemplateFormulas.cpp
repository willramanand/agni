#include "sema/capability/TemplateFormulas.hpp"

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/capability/InstanceTraits.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Agni::capability_detail {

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
                if (!item->m_Generics.empty() && !item->m_InstanceOf) {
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
        if (t.m_Form != Type::Form::Parameter) {
            return std::nullopt;
        }
        for (size_t i = 0; i < generics.size(); ++i) {
            if (generics[i].m_Type == t) {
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
            if (!cur || !seen.insert(cur).second || cur->Pointer() || cur->FnPointer()) {
                continue;
            }
            if (cur->m_Form == Type::Form::Named && cur->m_Traits) {
                if (const auto wit = writers.find(cur->m_Traits.get()); wit != writers.end()) {
                    std::visit(
                        [&](auto* target) {
                            if (target->m_InstanceOf) {
                                if (const auto tit = ptr_to_tmpl.find(target->m_InstanceOf);
                                    tit != ptr_to_tmpl.end()) {
                                    add_edge(tit->second, reader_ti);
                                }
                                for (const auto& arg : target->m_InstanceArgs) {
                                    stack.push_back(&arg);
                                }
                            }
                        },
                        items[wit->second]);
                }
            }
            if (cur->m_Element) {
                stack.push_back(cur->m_Element.get());
            }
            if (cur->m_Error) {
                stack.push_back(cur->m_Error.get());
            }
            if (cur->m_Params) {
                for (const auto& p : *cur->m_Params) {
                    stack.push_back(&p);
                }
            }
        }
    };

    for (size_t ti = 0; ti < tmpls.size(); ++ti) {
        std::visit(
            [&](auto* item) {
                each_field(*item, [&](const Type& f) { collect_type_tmpls(f, ti); });
                if constexpr (requires { item->m_AsyncFn; }) {
                    if (item->m_AsyncFn) {
                        for (const auto& p : item->m_AsyncFn->m_Parameters) {
                            collect_type_tmpls(p.m_Type, ti);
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
                            if (cur->m_Form == Type::Form::Named && cur->m_Traits) {
                                if (const auto wit = writers.find(cur->m_Traits.get());
                                    wit != writers.end()) {
                                    std::visit(
                                        [&](auto* target) {
                                            if (target->m_InstanceOf) {
                                                if (const auto tit =
                                                        ptr_to_tmpl.find(target->m_InstanceOf);
                                                    tit != ptr_to_tmpl.end() &&
                                                    tmpls[tit->second].component == cid) {
                                                    if (target->m_InstanceArgs.size() !=
                                                        item->m_Generics.size()) {
                                                        ok = false;
                                                        return;
                                                    }
                                                    for (size_t k = 0;
                                                         k < target->m_InstanceArgs.size(); ++k) {
                                                        if (target->m_InstanceArgs[k].m_Form !=
                                                                Type::Form::Parameter ||
                                                            !(target->m_InstanceArgs[k] ==
                                                              item->m_Generics[k].m_Type)) {
                                                            ok = false;
                                                            return;
                                                        }
                                                    }
                                                }
                                                for (const auto& arg : target->m_InstanceArgs) {
                                                    stack.push_back(&arg);
                                                }
                                            }
                                        },
                                        items[wit->second]);
                                }
                            }
                            if (cur->m_Element) {
                                stack.push_back(cur->m_Element.get());
                            }
                            if (cur->m_Error) {
                                stack.push_back(cur->m_Error.get());
                            }
                            if (cur->m_Params) {
                                for (const auto& p : *cur->m_Params) {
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
            if (cur->m_Form == Type::Form::Parameter || (cur->m_Traits && cur->m_Traits->m_Parametric)) {
                return true;
            }
            if (cur->m_Element) {
                stack.push_back(cur->m_Element.get());
            }
            if (cur->m_Error) {
                stack.push_back(cur->m_Error.get());
            }
            if (cur->m_Params) {
                for (const auto& p : *cur->m_Params) {
                    stack.push_back(&p);
                }
            }
            if (cur->m_Args) {
                for (const auto& a : *cur->m_Args) {
                    stack.push_back(&a.m_Type);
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
        switch (CapLeafRule(type.m_Form)) {
        case CapLeafRule::Parameter:
            if (const auto idx = find_param_index(enclosing_item.m_Generics, type)) {
                if (prop == CapProp::NullableZeroValid) {
                    return graph->MakeParam(*idx, CapProp::NullableZeroValid);
                }
                return graph->MakeParam(*idx, prop);
            }
            return UINT32_MAX;
        case CapLeafRule::RawPointer:
            return prop == CapProp::Copyable || prop == CapProp::NullableZeroValid
                       ? CapFormulaGraph::k_True
                       : CapFormulaGraph::k_False;
        case CapLeafRule::FnPointer:
            if (prop == CapProp::Copyable || prop == CapProp::Share || prop == CapProp::Transfer) {
                return CapFormulaGraph::k_True;
            }
            if (prop == CapProp::NullableZeroValid) {
                return type.CFnPointer() ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
            }
            return CapFormulaGraph::k_False;
        case CapLeafRule::Interface:
            return prop == CapProp::Copyable ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
        case CapLeafRule::SharedRef:
            if (type.m_Element && prop == CapProp::MutableBorrows) {
                return self(self, enclosing_item, *type.m_Element, prop, scc_overrides);
            }
            if (prop == CapProp::Copyable || prop == CapProp::Borrows) {
                return CapFormulaGraph::k_True;
            }
            if (prop == CapProp::Share || prop == CapProp::Transfer) {
                if (!type.m_Element || type.m_Element->m_Form == Type::Form::Interface) {
                    return CapFormulaGraph::k_False;
                }
                return self(self, enclosing_item, *type.m_Element, CapProp::Share, scc_overrides);
            }
            return CapFormulaGraph::k_False;
        case CapLeafRule::MutRef:
            if (prop == CapProp::Borrows || prop == CapProp::MutableBorrows) {
                return CapFormulaGraph::k_True;
            }
            if (prop == CapProp::Share || prop == CapProp::Transfer) {
                if (!type.m_Element) {
                    return CapFormulaGraph::k_False;
                }
                if (type.m_Element->m_Form == Type::Form::Interface) {
                    return (prop == CapProp::Transfer && type.m_Element->FnInterfaceTransfer())
                               ? CapFormulaGraph::k_True
                               : CapFormulaGraph::k_False;
                }
                return self(self, enclosing_item, *type.m_Element, prop, scc_overrides);
            }
            return CapFormulaGraph::k_False;
        case CapLeafRule::Owner:
            if (prop == CapProp::Cleanup) {
                return CapFormulaGraph::k_True;
            }
            if (prop == CapProp::Copyable || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::k_False;
            }
            if (prop == CapProp::ReleasedLinear && type.OwnedClosure()) {
                return CapFormulaGraph::k_True;
            }
            if (!type.m_Element) {
                return CapFormulaGraph::k_False;
            }
            if (type.m_Element->m_Form == Type::Form::Interface &&
                (prop == CapProp::Share || prop == CapProp::Transfer ||
                 prop == CapProp::ReloadSafe)) {
                return (prop == CapProp::Transfer && type.m_Element->FnInterfaceTransfer())
                           ? CapFormulaGraph::k_True
                           : CapFormulaGraph::k_False;
            }
            return self(self, enclosing_item, *type.m_Element, prop, scc_overrides);
        case CapLeafRule::Optional:
            if (prop == CapProp::Plain || prop == CapProp::NullableZeroValid || !type.m_Element) {
                return CapFormulaGraph::k_False;
            }
            return self(self, enclosing_item, *type.m_Element,
                        prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop,
                        scc_overrides);
        case CapLeafRule::Array:
            if (prop == CapProp::NullableZeroValid || !type.m_Element) {
                return CapFormulaGraph::k_False;
            }
            if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) &&
                type.m_Length == Type::k_Unsized) {
                return CapFormulaGraph::k_False;
            }
            return self(self, enclosing_item, *type.m_Element, prop, scc_overrides);
        case CapLeafRule::Result:
            if (prop == CapProp::Results) {
                return CapFormulaGraph::k_True;
            }
            if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::k_False;
            }
            if (is_universal_prop(prop)) {
                const uint32_t l =
                    type.m_Element ? self(self, enclosing_item, *type.m_Element, prop, scc_overrides)
                                 : CapFormulaGraph::k_True;
                const uint32_t r =
                    type.m_Error ? self(self, enclosing_item, *type.m_Error, prop, scc_overrides)
                               : CapFormulaGraph::k_True;
                if (l == UINT32_MAX || r == UINT32_MAX) {
                    return UINT32_MAX;
                }
                return graph->MakeAnd(l, r);
            } else {
                const uint32_t l =
                    type.m_Element ? self(self, enclosing_item, *type.m_Element, prop, scc_overrides)
                                 : CapFormulaGraph::k_False;
                const uint32_t r =
                    type.m_Error ? self(self, enclosing_item, *type.m_Error, prop, scc_overrides)
                               : CapFormulaGraph::k_False;
                if (l == UINT32_MAX || r == UINT32_MAX) {
                    return UINT32_MAX;
                }
                return graph->MakeOr(l, r);
            }
        case CapLeafRule::Tuple:
            if (prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                prop == CapProp::NullableZeroValid || prop == CapProp::LoanDrop || !type.m_Params) {
                return CapFormulaGraph::k_False;
            }
            if (is_universal_prop(prop)) {
                uint32_t acc = CapFormulaGraph::k_True;
                for (const auto& p : *type.m_Params) {
                    const uint32_t sub = self(self, enclosing_item, p, prop, scc_overrides);
                    if (sub == UINT32_MAX) {
                        return UINT32_MAX;
                    }
                    acc = graph->MakeAnd(acc, sub);
                }
                return acc;
            } else {
                uint32_t acc = CapFormulaGraph::k_False;
                for (const auto& p : *type.m_Params) {
                    const uint32_t sub = self(self, enclosing_item, p, prop, scc_overrides);
                    if (sub == UINT32_MAX) {
                        return UINT32_MAX;
                    }
                    acc = graph->MakeOr(acc, sub);
                }
                return acc;
            }
        case CapLeafRule::Nominal: {
            if (prop == CapProp::NullableZeroValid) {
                return CapFormulaGraph::k_False;
            }
            if (type.m_Traits) {
                if (const auto wit = writers.find(type.m_Traits.get()); wit != writers.end()) {
                    uint32_t out = CapFormulaGraph::k_False;
                    bool handled = false;
                    bool aborted = false;
                    std::visit(
                        [&](auto* target) {
                            if (target->m_InstanceOf) {
                                const CapFormulas* tf = nullptr;
                                if (const auto ov = scc_overrides.find(target->m_InstanceOf);
                                    ov != scc_overrides.end()) {
                                    tf = ov->second;
                                } else if (target->m_InstanceOf->m_CapFormulas.m_Valid) {
                                    tf = &target->m_InstanceOf->m_CapFormulas;
                                }
                                if (tf && tf->m_Valid && tf->m_Graph) {
                                    handled = true;
                                    const size_t n_args = target->m_InstanceArgs.size();
                                    std::vector<std::array<uint32_t, k_CapPropCount>> arg_f(n_args);
                                    std::vector<uint32_t> arg_is_opt(n_args,
                                                                     CapFormulaGraph::k_False);
                                    std::vector<uint32_t> arg_not_opt(n_args,
                                                                      CapFormulaGraph::k_True);
                                    for (size_t i = 0; i < n_args; ++i) {
                                        const auto& arg = target->m_InstanceArgs[i];
                                        for (size_t cp = 0; cp < k_CapPropCount; ++cp) {
                                            const uint32_t sub =
                                                self(self, enclosing_item, arg,
                                                     static_cast<CapProp>(cp), scc_overrides);
                                            if (sub == UINT32_MAX) {
                                                aborted = true;
                                                return;
                                            }
                                            arg_f[i][cp] = sub;
                                        }
                                        if (arg.m_Form == Type::Form::Optional) {
                                            arg_is_opt[i] = CapFormulaGraph::k_True;
                                            arg_not_opt[i] = CapFormulaGraph::k_False;
                                        } else if (const auto pidx = find_param_index(
                                                       enclosing_item.m_Generics, arg)) {
                                            arg_is_opt[i] = graph->MakeParamOpt(*pidx, true);
                                            arg_not_opt[i] = graph->MakeParamOpt(*pidx, false);
                                        }
                                    }
                                    std::unordered_map<uint32_t, uint32_t> memo;
                                    out = graph->Substitute(*tf->m_Graph,
                                                            tf->m_Props[static_cast<size_t>(prop)],
                                                            arg_f, arg_is_opt, arg_not_opt, memo);
                                    if (prop == CapProp::LoanDrop &&
                                        target->m_InstanceOf->m_Destructor != nullptr) {
                                        const uint32_t target_borrows = graph->Substitute(
                                            *tf->m_Graph,
                                            tf->m_Props[static_cast<size_t>(CapProp::Borrows)], arg_f,
                                            arg_is_opt, arg_not_opt, memo);
                                        out = graph->MakeOr(out, target_borrows);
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
            return Caps::Of(type).Get(prop) ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
        }
        }
        return CapFormulaGraph::k_False;
    };

    auto eval_template_prop =
        [&](const auto& item, CapProp prop, const std::array<uint32_t, k_CapPropCount>& cur_props,
            const std::unordered_map<const void*, const CapFormulas*>& scc_overrides) -> uint32_t {
        const auto* traits_ptr = item.m_Type.m_Traits.get();
        const bool is_enum = !std::is_same_v<std::decay_t<decltype(item)>, Structure>;
        bool is_closure = false;
        bool is_async = false;
        bool is_c_union = false;
        bool is_c_opaque = false;
        bool is_c_enum = false;
        if constexpr (requires { item.m_Fields; }) {
            is_closure = item.m_Closure != nullptr;
            is_async = item.m_AsyncFn != nullptr;
            is_c_union = item.m_CUnion;
            is_c_opaque = item.m_COpaque;
            is_c_enum = item.m_CEnum;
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
            return sub == UINT32_MAX ? UINT32_MAX : graph->MakeAnd(acc, sub);
        };
        const auto combine_or = [&](uint32_t acc, const Type& f, CapProp p) -> uint32_t {
            const uint32_t sub = bf(f, p);
            return sub == UINT32_MAX ? UINT32_MAX : graph->MakeOr(acc, sub);
        };
        const auto override_formula = [&](const std::vector<uint8_t>& needs) -> uint32_t {
            static constexpr std::pair<CapProp, uint8_t> table[] = {
                {CapProp::Share, k_MarkerNeedShare},
                {CapProp::Transfer, k_MarkerNeedTransfer},
                {CapProp::ReloadSafe, k_MarkerNeedReloadSafe},
                {CapProp::Copyable, k_MarkerNeedCopy},
                {CapProp::Plain, k_MarkerNeedPlain},
            };
            uint32_t acc = CapFormulaGraph::k_True;
            for (size_t i = 0; i < needs.size() && i < item.m_Generics.size(); ++i) {
                for (const auto& [req_prop, bit] : table) {
                    if (needs[i] & bit) {
                        acc = graph->MakeAnd(
                            acc, graph->MakeParam(static_cast<uint16_t>(i), req_prop));
                    }
                }
            }
            return acc;
        };

        switch (prop) {
        case CapProp::NullableZeroValid:
        case CapProp::Count:
            return CapFormulaGraph::k_False;
        case CapProp::LinearRoot:
            if (item.m_Linear) {
                return CapFormulaGraph::k_True;
            }
            if (is_view_type(item) || is_meta_descriptor(item) || traits_ptr->m_NeverDrops ||
                is_closure || is_async) {
                return CapFormulaGraph::k_False;
            } else {
                uint32_t acc = CapFormulaGraph::k_False;
                for (size_t i = 0; i < item.m_Generics.size(); ++i) {
                    if (item.m_Generics[i].m_Linear) {
                        acc = graph->MakeOr(
                            acc, graph->MakeParam(static_cast<uint16_t>(i), CapProp::Linear));
                    }
                }
                return acc;
            }
        case CapProp::Borrows:
            return traits_ptr->m_Borrows ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
        case CapProp::Copyable: {
            if constexpr (requires { item.m_ClosureOnce; }) {
                if (item.m_ClosureOnce || item.m_AsyncFn) {
                    return CapFormulaGraph::k_False;
                }
            }
            const bool has_copy_promise = item.m_PromisedCopy || item.m_PromisedPlain;
            if (item.m_NotCopy || traits_ptr->m_Destructor ||
                (strict_promises && item.m_PublicSymbol && !is_tuple_decl(item) &&
                 !has_copy_promise)) {
                return CapFormulaGraph::k_False;
            }
            const uint32_t lr = cur_props[static_cast<size_t>(CapProp::LinearRoot)];
            if (lr == CapFormulaGraph::k_True) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            if (!item.m_Linear && !is_view_type(item) && !is_meta_descriptor(item) &&
                !traits_ptr->m_NeverDrops && !is_closure && !is_async) {
                for (size_t i = 0; i < item.m_Generics.size(); ++i) {
                    if (item.m_Generics[i].m_Linear) {
                        acc = graph->MakeAnd(
                            acc, graph->MakeParamNotLinear(static_cast<uint16_t>(i)));
                    }
                }
            }
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Copyable); });
            if (aborted) {
                return UINT32_MAX;
            }
            if (strict_promises && item.m_PublicSymbol && !is_tuple_decl(item)) {
                const auto& effective_copy_needs =
                    item.m_PromisedCopy ? item.m_CopyNeeds : item.m_PlainNeeds;
                if (!effective_copy_needs.empty()) {
                    acc = graph->MakeAnd(acc, override_formula(effective_copy_needs));
                }
            }
            return acc;
        }
        case CapProp::Cleanup: {
            if (is_async) {
                return CapFormulaGraph::k_True;
            }
            if (traits_ptr->m_Destructor) {
                return CapFormulaGraph::k_True;
            }
            if (traits_ptr->m_NeverDrops) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Cleanup); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Results: {
            uint32_t acc = CapFormulaGraph::k_False;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Results); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Linear: {
            if (is_async) {
                return CapFormulaGraph::k_False;
            }
            if (traits_ptr->m_NeverDrops) {
                return CapFormulaGraph::k_False;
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
                if (traits_ptr->m_Destructor && !is_enum) {
                    if (const auto pidx = find_param_index(item.m_Generics, f)) {
                        fl = graph->MakeAnd(fl, graph->MakeParamOpt(*pidx, false));
                    }
                }
                acc = graph->MakeOr(acc, fl);
            });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReleasedLinear: {
            if (is_async) {
                return CapFormulaGraph::k_True;
            }
            if (traits_ptr->m_NeverDrops) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_False;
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
                } else if (traits_ptr->m_Destructor && !is_enum) {
                    if (const auto pidx = find_param_index(item.m_Generics, f)) {
                        const uint32_t fl = bf(f, CapProp::Linear);
                        if (!aborted) {
                            acc = graph->MakeOr(
                                acc, graph->MakeAnd(fl, graph->MakeParamOpt(*pidx, true)));
                        }
                    }
                }
            });
            if (aborted) {
                return UINT32_MAX;
            }
            if (traits_ptr->m_Destructor && !is_view_type(item)) {
                for (size_t i = 0; i < item.m_Generics.size(); ++i) {
                    acc = graph->MakeOr(
                        acc, graph->MakeParam(static_cast<uint16_t>(i), CapProp::ReleasedLinear));
                }
            }
            return acc;
        }
        case CapProp::Interior: {
            if (traits_ptr->m_InteriorRoot) {
                return CapFormulaGraph::k_True;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::Interior); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::MutableBorrows: {
            uint32_t acc = CapFormulaGraph::k_False;
            each_field(item,
                       [&](const Type& f) { acc = combine_or(acc, f, CapProp::MutableBorrows); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::LoanDrop: {
            if (traits_ptr->m_NeverDrops) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            each_field(item, [&](const Type& f) { acc = combine_or(acc, f, CapProp::LoanDrop); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Share: {
            if (item.m_NotShare || traits_ptr->m_InteriorRoot) {
                return CapFormulaGraph::k_False;
            }
            if constexpr (requires { item.m_AsyncFn; }) {
                if (item.m_AsyncFn) {
                    const auto policy = TaskPolicy(*item.m_AsyncFn);
                    if (policy == "local" || policy == "no_share") {
                        return CapFormulaGraph::k_False;
                    }
                    uint32_t acc = CapFormulaGraph::k_True;
                    for (const auto& p : item.m_AsyncFn->m_Parameters) {
                        acc = combine_and(acc, p.m_Type, CapProp::Share);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.m_UnsafeShare) {
                return override_formula(item.m_ShareNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Share); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Transfer: {
            if (item.m_NotTransfer) {
                return CapFormulaGraph::k_False;
            }
            if constexpr (requires { item.m_AsyncFn; }) {
                if (item.m_AsyncFn) {
                    const auto policy = TaskPolicy(*item.m_AsyncFn);
                    if (policy == "local") {
                        return CapFormulaGraph::k_False;
                    }
                    uint32_t acc = CapFormulaGraph::k_True;
                    for (const auto& p : item.m_AsyncFn->m_Parameters) {
                        acc = combine_and(acc, p.m_Type, CapProp::Transfer);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.m_UnsafeTransfer) {
                return override_formula(item.m_TransferNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Transfer); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReloadSafe: {
            if (item.m_NotReloadSafe || traits_ptr->m_Borrows || is_closure) {
                return CapFormulaGraph::k_False;
            }
            if (item.m_UnsafeReloadSafe) {
                return override_formula(item.m_ReloadSafeNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            each_field(item,
                       [&](const Type& f) { acc = combine_and(acc, f, CapProp::ReloadSafe); });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Plain: {
            if (item.m_NotCopy || is_enum || traits_ptr->m_NeverDrops || traits_ptr->m_Destructor ||
                is_c_union || is_c_opaque || is_closure || is_async ||
                (strict_promises && item.m_PublicSymbol && !is_tuple_decl(item) &&
                 !item.m_PromisedPlain)) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::Plain); });
            if (aborted) {
                return UINT32_MAX;
            }
            if (strict_promises && item.m_PublicSymbol && !is_tuple_decl(item) &&
                !item.m_PlainNeeds.empty()) {
                acc = graph->MakeAnd(acc, override_formula(item.m_PlainNeeds));
            }
            return acc;
        }
        case CapProp::ZeroValid: {
            if (is_enum) {
                return CapFormulaGraph::k_False;
            }
            if (is_c_enum) {
                return CapFormulaGraph::k_True;
            }
            if (traits_ptr->m_NeverDrops || traits_ptr->m_Destructor || is_c_opaque || is_closure ||
                is_async) {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            each_field(item, [&](const Type& f) { acc = combine_and(acc, f, CapProp::ZeroValid); });
            return aborted ? UINT32_MAX : acc;
        }
        }
        return CapFormulaGraph::k_False;
    };

    for (const auto& members : sccs) {
        if (!check_cyclic_identity(members)) {
            continue;
        }
        std::vector<CapFormulas> working(members.size());
        std::unordered_map<const void*, const CapFormulas*> scc_overrides;
        scc_overrides.reserve(members.size());
        for (size_t mi = 0; mi < members.size(); ++mi) {
            working[mi].m_Valid = true;
            working[mi].m_Graph = graph;
            for (size_t p = 0; p < k_CapPropCount; ++p) {
                working[mi].m_Props[p] = is_universal_prop(static_cast<CapProp>(p))
                                           ? CapFormulaGraph::k_True
                                           : CapFormulaGraph::k_False;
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
                        std::array<uint32_t, k_CapPropCount> next = working[mi].m_Props;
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
                        for (size_t p = 0; p < k_CapPropCount; ++p) {
                            const auto prop = static_cast<CapProp>(p);
                            if (prop != CapProp::LinearRoot && prop != CapProp::NullableZeroValid) {
                                update_p(prop);
                                if (!ok) {
                                    return;
                                }
                            }
                        }
                        working[mi].m_Props = next;
                    },
                    items[tmpl.entry_id]);
                if (!ok) {
                    break;
                }
            }
        }
        if (ok && !changed) {
            for (size_t mi = 0; mi < members.size(); ++mi) {
                std::visit([&](auto* item) { item->m_CapFormulas = working[mi]; },
                           items[tmpls[members[mi]].entry_id]);
            }
        }
    }
}

} // namespace Agni::capability_detail
