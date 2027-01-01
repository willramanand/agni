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
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Agni::CapabilityDetail
{

auto CountItemComponents(std::vector<ItemNode>& nodes) -> size_t
{
    const auto k_Order = PostorderReaders(nodes);
    std::vector<size_t> queue;
    size_t components = 0;
    for (const size_t k_Root : std::views::reverse(k_Order))
    {
        if (nodes[k_Root].m_Component != 0)
        {
            continue;
        }
        ++components;
        queue.clear();
        nodes[k_Root].m_Component = components;
        queue.push_back(k_Root);
        for (size_t i = 0; i < queue.size(); ++i)
        {
            for (const size_t k_Input : nodes[queue[i]].m_Inputs)
            {
                if (nodes[k_Input].m_Component == 0)
                {
                    nodes[k_Input].m_Component = components;
                    queue.push_back(k_Input);
                }
            }
        }
    }
    return components;
}

void BuildTemplateFormulas(const std::vector<std::variant<Structure*, Enumeration*>>& items,
                           const std::unordered_map<const TypeTraits*, size_t>& writers,
                           const std::shared_ptr<CapFormulaGraph>& graph, bool strictPromises)
{
    struct TmplInfo
    {
        size_t m_EntryId = 0;
        const void* m_DeclPtr = nullptr;
        bool m_IsStruct = false;
        std::vector<size_t> m_Deps;
        size_t m_Component = 0;
        bool m_PolymorphicScc = false;
    };
    std::vector<TmplInfo> tmpls;
    std::unordered_map<const void*, size_t> ptrToTmpl;
    for (size_t id = 0; id < items.size(); ++id)
    {
        std::visit(
            [&](auto* item)
            {
                if (!item->m_Generics.empty() && !item->m_InstanceOf)
                {
                    const size_t k_Ti = tmpls.size();
                    tmpls.push_back({id, item, std::is_same_v<decltype(item), Structure*>, {}});
                    ptrToTmpl.emplace(item, k_Ti);
                }
            },
            items[id]);
    }
    if (tmpls.empty())
    {
        return;
    }

    auto findParamIndex = [](const auto& generics, const Type& t) -> std::optional<uint16_t>
    {
        if (t.m_Form != Type::Form::Parameter)
        {
            return std::nullopt;
        }
        for (size_t i = 0; i < generics.size(); ++i)
        {
            if (generics[i].m_Type == t)
            {
                return static_cast<uint16_t>(i);
            }
        }
        return std::nullopt;
    };

    // Collect template dependencies (including nested parametric instances inside fields).
    std::vector<ItemNode> tnodes(tmpls.size());
    auto addEdge = [&](size_t fromTmpl, size_t toTmpl)
    {
        auto& input = tnodes[fromTmpl];
        if (input.m_LastReader != toTmpl)
        {
            input.m_LastReader = toTmpl;
            tnodes[toTmpl].m_Inputs.push_back(fromTmpl);
            input.m_Readers.push_back(toTmpl);
        }
    };

    auto collectTypeTmpls = [&](const Type& rootType, size_t readerTi)
    {
        std::vector<const Type*> stack{&rootType};
        std::unordered_set<const Type*> seen;
        while (!stack.empty())
        {
            const Type* cur = stack.back();
            stack.pop_back();
            if (!cur || !seen.insert(cur).second || cur->Pointer() || cur->FnPointer())
            {
                continue;
            }
            if (cur->m_Form == Type::Form::Named && cur->m_Traits)
            {
                if (const auto k_Wit = writers.find(cur->m_Traits.get()); k_Wit != writers.end())
                {
                    std::visit(
                        [&](auto* target)
                        {
                            if (target->m_InstanceOf)
                            {
                                if (const auto k_Tit = ptrToTmpl.find(target->m_InstanceOf); k_Tit != ptrToTmpl.end())
                                {
                                    addEdge(k_Tit->second, readerTi);
                                }
                                for (const auto& arg : target->m_InstanceArgs)
                                {
                                    stack.push_back(&arg);
                                }
                            }
                        },
                        items[k_Wit->second]);
                }
            }
            if (cur->m_Element)
            {
                stack.push_back(cur->m_Element.get());
            }
            if (cur->m_Error)
            {
                stack.push_back(cur->m_Error.get());
            }
            if (cur->m_Params)
            {
                for (const auto& p : *cur->m_Params)
                {
                    stack.push_back(&p);
                }
            }
        }
    };

    for (size_t ti = 0; ti < tmpls.size(); ++ti)
    {
        std::visit(
            [&](auto* item)
            {
                EachField(*item,
                          [&](const Type& f)
                          {
                              collectTypeTmpls(f, ti);
                          });
                if constexpr (requires { item->m_AsyncFn; })
                {
                    if (item->m_AsyncFn)
                    {
                        for (const auto& p : item->m_AsyncFn->m_Parameters)
                        {
                            collectTypeTmpls(p.m_Type, ti);
                        }
                    }
                }
            },
            items[tmpls[ti].m_EntryId]);
    }

    // Kosaraju SCC on templates.
    const auto k_Order = PostorderReaders(tnodes);
    std::vector<std::vector<size_t>> sccs;
    std::vector<size_t> queue;
    for (const size_t k_Root : std::views::reverse(k_Order))
    {
        if (tnodes[k_Root].m_Component != 0)
        {
            continue;
        }
        const size_t k_Cid = sccs.size() + 1;
        auto& members = sccs.emplace_back();
        queue.clear();
        tnodes[k_Root].m_Component = k_Cid;
        queue.push_back(k_Root);
        for (size_t i = 0; i < queue.size(); ++i)
        {
            const size_t k_Cur = queue[i];
            members.push_back(k_Cur);
            tmpls[k_Cur].m_Component = k_Cid;
            for (const size_t k_Inp : tnodes[k_Cur].m_Inputs)
            {
                if (tnodes[k_Inp].m_Component == 0)
                {
                    tnodes[k_Inp].m_Component = k_Cid;
                    queue.push_back(k_Inp);
                }
            }
        }
    }

    // Check whether each SCC has any cyclic intra-SCC call with non-identity arguments.
    const auto k_CheckCyclicIdentity = [&](const std::vector<size_t>& members) -> bool
    {
        if (members.size() == 1)
        {
            const size_t k_Ti = members[0];
            bool selfLoop = false;
            for (const size_t k_Inp : tnodes[k_Ti].m_Inputs)
            {
                if (k_Inp == k_Ti)
                {
                    selfLoop = true;
                    break;
                }
            }
            if (!selfLoop)
            {
                return true;
            }
        }
        const size_t k_Cid = tmpls[members[0]].m_Component;
        for (const size_t k_Ti : members)
        {
            bool ok = true;
            std::visit(
                [&](auto* item)
                {
                    auto checkType = [&](const Type& rootType)
                    {
                        std::vector<const Type*> stack{&rootType};
                        std::unordered_set<const Type*> seen;
                        while (!stack.empty() && ok)
                        {
                            const Type* cur = stack.back();
                            stack.pop_back();
                            if (!cur || !seen.insert(cur).second)
                            {
                                continue;
                            }
                            if (cur->m_Form == Type::Form::Named && cur->m_Traits)
                            {
                                if (const auto k_Wit = writers.find(cur->m_Traits.get()); k_Wit != writers.end())
                                {
                                    std::visit(
                                        [&](auto* target)
                                        {
                                            if (target->m_InstanceOf)
                                            {
                                                if (const auto k_Tit = ptrToTmpl.find(target->m_InstanceOf);
                                                    k_Tit != ptrToTmpl.end() &&
                                                    tmpls[k_Tit->second].m_Component == k_Cid)
                                                {
                                                    if (target->m_InstanceArgs.size() != item->m_Generics.size())
                                                    {
                                                        ok = false;
                                                        return;
                                                    }
                                                    for (size_t k = 0; k < target->m_InstanceArgs.size(); ++k)
                                                    {
                                                        if (target->m_InstanceArgs[k].m_Form != Type::Form::Parameter ||
                                                            !(target->m_InstanceArgs[k] == item->m_Generics[k].m_Type))
                                                        {
                                                            ok = false;
                                                            return;
                                                        }
                                                    }
                                                }
                                                for (const auto& arg : target->m_InstanceArgs)
                                                {
                                                    stack.push_back(&arg);
                                                }
                                            }
                                        },
                                        items[k_Wit->second]);
                                }
                            }
                            if (cur->m_Element)
                            {
                                stack.push_back(cur->m_Element.get());
                            }
                            if (cur->m_Error)
                            {
                                stack.push_back(cur->m_Error.get());
                            }
                            if (cur->m_Params)
                            {
                                for (const auto& p : *cur->m_Params)
                                {
                                    stack.push_back(&p);
                                }
                            }
                        }
                    };
                    EachField(*item,
                              [&](const Type& f)
                              {
                                  checkType(f);
                              });
                },
                items[tmpls[k_Ti].m_EntryId]);
            if (!ok)
            {
                return false;
            }
        }
        return true;
    };

    auto typeMentionsParam = [](const Type& rootType) -> bool
    {
        std::vector<const Type*> stack{&rootType};
        std::unordered_set<const Type*> seen;
        while (!stack.empty())
        {
            const Type* cur = stack.back();
            stack.pop_back();
            if (!cur || !seen.insert(cur).second)
            {
                continue;
            }
            if (cur->m_Form == Type::Form::Parameter || (cur->m_Traits && cur->m_Traits->m_Parametric))
            {
                return true;
            }
            if (cur->m_Element)
            {
                stack.push_back(cur->m_Element.get());
            }
            if (cur->m_Error)
            {
                stack.push_back(cur->m_Error.get());
            }
            if (cur->m_Params)
            {
                for (const auto& p : *cur->m_Params)
                {
                    stack.push_back(&p);
                }
            }
            if (cur->m_Args)
            {
                for (const auto& a : *cur->m_Args)
                {
                    stack.push_back(&a.m_Type);
                }
            }
        }
        return false;
    };

    struct TypePropKey
    {
        const Type* m_Type = nullptr;
        CapProp m_Prop = CapProp::Copyable;
        auto operator==(const TypePropKey&) const -> bool = default;
    };
    struct TypePropKeyHash
    {
        auto operator()(const TypePropKey& k) const noexcept -> size_t
        {
            uint64_t h = static_cast<uint64_t>(std::hash<const Type*>{}(k.m_Type));
            h ^= static_cast<uint64_t>(k.m_Prop) * 0x9e3779b97f4a7c15ULL;
            h ^= h >> 33U;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33U;
            return static_cast<size_t>(h);
        }
    };
    using TypeFormulaMemo = std::unordered_map<TypePropKey, uint32_t, TypePropKeyHash>;

    // Helper: construct a formula for `type` & `prop` inside `enclosing_item` (which has
    // `generics`). Memoized within a single evaluation state so nested generics do not
    // re-expand `k_CapPropCount^depth` times.
    auto buildTypeFormula = [&](auto&& self, const auto& enclosingItem, const Type& type, CapProp prop,
                                const std::unordered_map<const void*, const CapFormulas*>& sccOverrides,
                                TypeFormulaMemo& typeMemo) -> uint32_t
    {
        const TypePropKey k_MemoKey{&type, prop};
        if (const auto k_Hit = typeMemo.find(k_MemoKey); k_Hit != typeMemo.end())
        {
            return k_Hit->second;
        }
        const auto k_Recurse = [&](const Type& child, CapProp childProp) -> uint32_t
        {
            return self(self, enclosingItem, child, childProp, sccOverrides, typeMemo);
        };
        const uint32_t k_Result = [&]() -> uint32_t
        {
            switch (CapLeafRule(type.m_Form))
            {
            case CapLeafRule::Parameter:
                if (const auto k_Idx = findParamIndex(enclosingItem.m_Generics, type))
                {
                    if (prop == CapProp::NullableZeroValid)
                    {
                        return graph->MakeParam(*k_Idx, CapProp::NullableZeroValid);
                    }
                    return graph->MakeParam(*k_Idx, prop);
                }
                return UINT32_MAX;
            case CapLeafRule::RawPointer:
                return prop == CapProp::Copyable || prop == CapProp::NullableZeroValid ? CapFormulaGraph::k_True
                                                                                       : CapFormulaGraph::k_False;
            case CapLeafRule::FnPointer:
                if (prop == CapProp::Copyable || prop == CapProp::Share || prop == CapProp::Transfer)
                {
                    return CapFormulaGraph::k_True;
                }
                if (prop == CapProp::NullableZeroValid)
                {
                    return type.CFnPointer() ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
                }
                return CapFormulaGraph::k_False;
            case CapLeafRule::Interface:
                return prop == CapProp::Copyable ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
            case CapLeafRule::SharedRef:
                if (type.m_Element && prop == CapProp::MutableBorrows)
                {
                    return k_Recurse(*type.m_Element, prop);
                }
                if (prop == CapProp::Copyable || prop == CapProp::Borrows)
                {
                    return CapFormulaGraph::k_True;
                }
                if (prop == CapProp::Share || prop == CapProp::Transfer)
                {
                    if (!type.m_Element)
                    {
                        return CapFormulaGraph::k_False;
                    }
                    if (type.m_Element->m_Form == Type::Form::Interface)
                    {
                        return type.InterfaceRefMeetsMarker(prop == CapProp::Share, prop == CapProp::Transfer)
                                   ? CapFormulaGraph::k_True
                                   : CapFormulaGraph::k_False;
                    }
                    return k_Recurse(*type.m_Element, CapProp::Share);
                }
                return CapFormulaGraph::k_False;
            case CapLeafRule::MutRef:
                if (prop == CapProp::Borrows || prop == CapProp::MutableBorrows)
                {
                    return CapFormulaGraph::k_True;
                }
                if (prop == CapProp::Share || prop == CapProp::Transfer)
                {
                    if (!type.m_Element)
                    {
                        return CapFormulaGraph::k_False;
                    }
                    if (type.m_Element->m_Form == Type::Form::Interface)
                    {
                        return type.InterfaceRefMeetsMarker(prop == CapProp::Share, prop == CapProp::Transfer)
                                   ? CapFormulaGraph::k_True
                                   : CapFormulaGraph::k_False;
                    }
                    return k_Recurse(*type.m_Element, prop);
                }
                return CapFormulaGraph::k_False;
            case CapLeafRule::Owner:
                if (prop == CapProp::Cleanup)
                {
                    return CapFormulaGraph::k_True;
                }
                if (prop == CapProp::Copyable || prop == CapProp::Plain || prop == CapProp::ZeroValid ||
                    prop == CapProp::NullableZeroValid)
                {
                    return CapFormulaGraph::k_False;
                }
                if (prop == CapProp::ReleasedLinear && type.OwnedClosure())
                {
                    return CapFormulaGraph::k_True;
                }
                if (!type.m_Element)
                {
                    return CapFormulaGraph::k_False;
                }
                if (type.m_Element->m_Form == Type::Form::Interface &&
                    (prop == CapProp::Share || prop == CapProp::Transfer || prop == CapProp::ReloadSafe))
                {
                    return (prop == CapProp::Transfer && type.m_Element->FnInterfaceTransfer())
                               ? CapFormulaGraph::k_True
                               : CapFormulaGraph::k_False;
                }
                return k_Recurse(*type.m_Element, prop);
            case CapLeafRule::Optional:
                if (prop == CapProp::Plain || prop == CapProp::NullableZeroValid || !type.m_Element)
                {
                    return CapFormulaGraph::k_False;
                }
                return k_Recurse(*type.m_Element, prop == CapProp::ZeroValid ? CapProp::NullableZeroValid : prop);
            case CapLeafRule::Array:
                if (prop == CapProp::NullableZeroValid || !type.m_Element)
                {
                    return CapFormulaGraph::k_False;
                }
                if ((prop == CapProp::Plain || prop == CapProp::ZeroValid) && type.m_Length == Type::k_Unsized)
                {
                    return CapFormulaGraph::k_False;
                }
                return k_Recurse(*type.m_Element, prop);
            case CapLeafRule::Result:
                if (prop == CapProp::Results)
                {
                    return CapFormulaGraph::k_True;
                }
                if (prop == CapProp::Plain || prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid)
                {
                    return CapFormulaGraph::k_False;
                }
                if (IsUniversalProp(prop))
                {
                    const uint32_t k_L = type.m_Element ? k_Recurse(*type.m_Element, prop) : CapFormulaGraph::k_True;
                    const uint32_t k_R = type.m_Error ? k_Recurse(*type.m_Error, prop) : CapFormulaGraph::k_True;
                    if (k_L == UINT32_MAX || k_R == UINT32_MAX)
                    {
                        return UINT32_MAX;
                    }
                    return graph->MakeAnd(k_L, k_R);
                }
                else
                {
                    const uint32_t k_L = type.m_Element ? k_Recurse(*type.m_Element, prop) : CapFormulaGraph::k_False;
                    const uint32_t k_R = type.m_Error ? k_Recurse(*type.m_Error, prop) : CapFormulaGraph::k_False;
                    if (k_L == UINT32_MAX || k_R == UINT32_MAX)
                    {
                        return UINT32_MAX;
                    }
                    return graph->MakeOr(k_L, k_R);
                }
            case CapLeafRule::Tuple:
                if (prop == CapProp::Plain || prop == CapProp::ZeroValid || prop == CapProp::NullableZeroValid ||
                    prop == CapProp::LoanDrop || !type.m_Params)
                {
                    return CapFormulaGraph::k_False;
                }
                if (IsUniversalProp(prop))
                {
                    uint32_t acc = CapFormulaGraph::k_True;
                    for (const auto& p : *type.m_Params)
                    {
                        const uint32_t k_Sub = k_Recurse(p, prop);
                        if (k_Sub == UINT32_MAX)
                        {
                            return UINT32_MAX;
                        }
                        acc = graph->MakeAnd(acc, k_Sub);
                    }
                    return acc;
                }
                else
                {
                    uint32_t acc = CapFormulaGraph::k_False;
                    for (const auto& p : *type.m_Params)
                    {
                        const uint32_t k_Sub = k_Recurse(p, prop);
                        if (k_Sub == UINT32_MAX)
                        {
                            return UINT32_MAX;
                        }
                        acc = graph->MakeOr(acc, k_Sub);
                    }
                    return acc;
                }
            case CapLeafRule::Nominal:
            {
                if (prop == CapProp::NullableZeroValid)
                {
                    return CapFormulaGraph::k_False;
                }
                if (type.m_Traits)
                {
                    if (const auto k_Wit = writers.find(type.m_Traits.get()); k_Wit != writers.end())
                    {
                        uint32_t out = CapFormulaGraph::k_False;
                        bool handled = false;
                        bool aborted = false;
                        std::visit(
                            [&](auto* target)
                            {
                                if (target->m_InstanceOf)
                                {
                                    if (prop == CapProp::Plain && target->m_Type.m_Traits &&
                                        !target->m_Type.m_Traits->m_Parametric && !typeMentionsParam(type))
                                    {
                                        // Preserve the settled concrete layout predicate (noPadding) instead of
                                        // substituting a symbolic Plain formula that cannot represent padding.
                                        handled = true;
                                        out = target->m_Type.m_Traits->m_Plain ? CapFormulaGraph::k_True
                                                                               : CapFormulaGraph::k_False;
                                        return;
                                    }
                                    const CapFormulas* tf = nullptr;
                                    if (const auto k_Ov = sccOverrides.find(target->m_InstanceOf);
                                        k_Ov != sccOverrides.end())
                                    {
                                        tf = k_Ov->second;
                                    }
                                    else if (target->m_InstanceOf->m_CapFormulas.m_Valid)
                                    {
                                        tf = &target->m_InstanceOf->m_CapFormulas;
                                    }
                                    if (tf && tf->m_Valid && tf->m_Graph)
                                    {
                                        handled = true;
                                        const size_t k_NArgs = target->m_InstanceArgs.size();
                                        std::vector<std::array<uint32_t, k_CapPropCount>> argF(k_NArgs);
                                        std::vector<uint32_t> argIsOpt(k_NArgs, CapFormulaGraph::k_False);
                                        std::vector<uint32_t> argNotOpt(k_NArgs, CapFormulaGraph::k_True);
                                        for (size_t i = 0; i < k_NArgs; ++i)
                                        {
                                            const auto& arg = target->m_InstanceArgs[i];
                                            for (size_t cp = 0; cp < k_CapPropCount; ++cp)
                                            {
                                                const uint32_t k_Sub = k_Recurse(arg, static_cast<CapProp>(cp));
                                                if (k_Sub == UINT32_MAX)
                                                {
                                                    aborted = true;
                                                    return;
                                                }
                                                argF[i][cp] = k_Sub;
                                            }
                                            if (arg.m_Form == Type::Form::Optional)
                                            {
                                                argIsOpt[i] = CapFormulaGraph::k_True;
                                                argNotOpt[i] = CapFormulaGraph::k_False;
                                            }
                                            else if (const auto k_Pidx = findParamIndex(enclosingItem.m_Generics, arg))
                                            {
                                                argIsOpt[i] = graph->MakeParamOpt(*k_Pidx, true);
                                                argNotOpt[i] = graph->MakeParamOpt(*k_Pidx, false);
                                            }
                                        }
                                        std::unordered_map<uint32_t, uint32_t> memo;
                                        out = graph->Substitute(*tf->m_Graph, tf->m_Props[static_cast<size_t>(prop)],
                                                                argF, argIsOpt, argNotOpt, memo);
                                        if (prop == CapProp::LoanDrop && target->m_InstanceOf->m_Destructor != nullptr)
                                        {
                                            const uint32_t k_TargetBorrows = graph->Substitute(
                                                *tf->m_Graph, tf->m_Props[static_cast<size_t>(CapProp::Borrows)], argF,
                                                argIsOpt, argNotOpt, memo);
                                            out = graph->MakeOr(out, k_TargetBorrows);
                                        }
                                    }
                                }
                            },
                            items[k_Wit->second]);
                        if (aborted)
                        {
                            return UINT32_MAX;
                        }
                        if (handled)
                        {
                            return out;
                        }
                    }
                }
                if (typeMentionsParam(type))
                {
                    return UINT32_MAX;
                }
                return Caps::Of(type).Get(prop) ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
            }
            }
            return CapFormulaGraph::k_False;
        }();
        typeMemo.emplace(k_MemoKey, k_Result);
        return k_Result;
    };

    auto evalTemplateProp = [&](const auto& item, CapProp prop, const std::array<uint32_t, k_CapPropCount>& curProps,
                                const std::unordered_map<const void*, const CapFormulas*>& sccOverrides) -> uint32_t
    {
        const auto* traitsPtr = item.m_Type.m_Traits.get();
        const bool k_IsEnum = !std::is_same_v<std::decay_t<decltype(item)>, Structure>;
        struct KindFlags
        {
            bool m_IsClosure = false;
            bool m_IsAsync = false;
            bool m_IsCUnion = false;
            bool m_IsCOpaque = false;
            bool m_IsCEnum = false;
        };
        const KindFlags k_Flags = [&]
        {
            KindFlags out;
            if constexpr (requires { item.m_Fields; })
            {
                out.m_IsClosure = item.m_Closure != nullptr;
                out.m_IsAsync = item.m_AsyncFn != nullptr;
                out.m_IsCUnion = item.m_CUnion;
                out.m_IsCOpaque = item.m_COpaque;
                out.m_IsCEnum = item.m_CEnum;
            }
            return out;
        }();
        bool aborted = false;
        TypeFormulaMemo typeMemo;
        const auto k_Bf = [&](const Type& t, CapProp p) -> uint32_t
        {
            if (aborted)
            {
                return UINT32_MAX;
            }
            const uint32_t k_R = buildTypeFormula(buildTypeFormula, item, t, p, sccOverrides, typeMemo);
            if (k_R == UINT32_MAX)
            {
                aborted = true;
            }
            return k_R;
        };
        const auto k_CombineAnd = [&](uint32_t acc, const Type& f, CapProp p) -> uint32_t
        {
            const uint32_t k_Sub = k_Bf(f, p);
            return k_Sub == UINT32_MAX ? UINT32_MAX : graph->MakeAnd(acc, k_Sub);
        };
        const auto k_CombineOr = [&](uint32_t acc, const Type& f, CapProp p) -> uint32_t
        {
            const uint32_t k_Sub = k_Bf(f, p);
            return k_Sub == UINT32_MAX ? UINT32_MAX : graph->MakeOr(acc, k_Sub);
        };
        const auto k_OverrideFormula = [&](const std::vector<uint8_t>& needs) -> uint32_t
        {
            static constexpr std::pair<CapProp, uint8_t> k_Table[] = {
                {CapProp::Share, k_MarkerNeedShare},           {CapProp::Transfer, k_MarkerNeedTransfer},
                {CapProp::ReloadSafe, k_MarkerNeedReloadSafe}, {CapProp::Copyable, k_MarkerNeedCopy},
                {CapProp::Plain, k_MarkerNeedPlain},
            };
            uint32_t acc = CapFormulaGraph::k_True;
            for (size_t i = 0; i < needs.size() && i < item.m_Generics.size(); ++i)
            {
                for (const auto& [k_ReqProp, k_Bit] : k_Table)
                {
                    if (needs[i] & k_Bit)
                    {
                        acc = graph->MakeAnd(acc, graph->MakeParam(static_cast<uint16_t>(i), k_ReqProp));
                    }
                }
            }
            return acc;
        };

        switch (prop)
        {
        case CapProp::NullableZeroValid:
        case CapProp::Count:
            return CapFormulaGraph::k_False;
        case CapProp::LinearRoot:
            if (item.m_Linear)
            {
                return CapFormulaGraph::k_True;
            }
            if (IsViewType(item) || IsMetaDescriptor(item) || traitsPtr->m_NeverDrops || k_Flags.m_IsClosure ||
                k_Flags.m_IsAsync)
            {
                return CapFormulaGraph::k_False;
            }
            else
            {
                uint32_t acc = CapFormulaGraph::k_False;
                for (size_t i = 0; i < item.m_Generics.size(); ++i)
                {
                    if (item.m_Generics[i].m_Linear)
                    {
                        acc = graph->MakeOr(acc, graph->MakeParam(static_cast<uint16_t>(i), CapProp::Linear));
                    }
                }
                return acc;
            }
        case CapProp::Borrows:
            return traitsPtr->m_Borrows ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
        case CapProp::Copyable:
        {
            if constexpr (requires { item.m_ClosureOnce; })
            {
                if (item.m_ClosureOnce || item.m_AsyncFn)
                {
                    return CapFormulaGraph::k_False;
                }
            }
            const bool k_HasCopyPromise = item.m_PromisedCopy || item.m_PromisedPlain;
            if (item.m_NotCopy || traitsPtr->m_Destructor ||
                (strictPromises && item.m_PublicSymbol && !IsTupleDecl(item) && !k_HasCopyPromise))
            {
                return CapFormulaGraph::k_False;
            }
            const uint32_t k_Lr = curProps[static_cast<size_t>(CapProp::LinearRoot)];
            if (k_Lr == CapFormulaGraph::k_True)
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            if (!item.m_Linear && !IsViewType(item) && !IsMetaDescriptor(item) && !traitsPtr->m_NeverDrops &&
                !k_Flags.m_IsClosure && !k_Flags.m_IsAsync)
            {
                for (size_t i = 0; i < item.m_Generics.size(); ++i)
                {
                    if (item.m_Generics[i].m_Linear)
                    {
                        acc = graph->MakeAnd(acc, graph->MakeParamNotLinear(static_cast<uint16_t>(i)));
                    }
                }
            }
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::Copyable);
                      });
            if (aborted)
            {
                return UINT32_MAX;
            }
            if (strictPromises && item.m_PublicSymbol && !IsTupleDecl(item))
            {
                const auto& effectiveCopyNeeds = item.m_PromisedCopy ? item.m_CopyNeeds : item.m_PlainNeeds;
                if (!effectiveCopyNeeds.empty())
                {
                    acc = graph->MakeAnd(acc, k_OverrideFormula(effectiveCopyNeeds));
                }
            }
            return acc;
        }
        case CapProp::Cleanup:
        {
            if (k_Flags.m_IsAsync)
            {
                return CapFormulaGraph::k_True;
            }
            if (traitsPtr->m_Destructor)
            {
                return CapFormulaGraph::k_True;
            }
            if (traitsPtr->m_NeverDrops)
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineOr(acc, f, CapProp::Cleanup);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Results:
        {
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineOr(acc, f, CapProp::Results);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Linear:
        {
            if (k_Flags.m_IsAsync)
            {
                return CapFormulaGraph::k_False;
            }
            if (traitsPtr->m_NeverDrops)
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = curProps[static_cast<size_t>(CapProp::LinearRoot)];
            EachField(item,
                      [&](const Type& f)
                      {
                          if (aborted || DropFnReleases(*traitsPtr, f))
                          {
                              return;
                          }
                          uint32_t fl = k_Bf(f, CapProp::Linear);
                          if (aborted)
                          {
                              return;
                          }
                          if (traitsPtr->m_Destructor && !k_IsEnum)
                          {
                              if (const auto k_Pidx = findParamIndex(item.m_Generics, f))
                              {
                                  fl = graph->MakeAnd(fl, graph->MakeParamOpt(*k_Pidx, false));
                              }
                          }
                          acc = graph->MakeOr(acc, fl);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReleasedLinear:
        {
            if (k_Flags.m_IsAsync)
            {
                return CapFormulaGraph::k_True;
            }
            if (traitsPtr->m_NeverDrops)
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          if (aborted)
                          {
                              return;
                          }
                          acc = k_CombineOr(acc, f, CapProp::ReleasedLinear);
                          if (aborted)
                          {
                              return;
                          }
                          if (DropFnReleases(*traitsPtr, f))
                          {
                              acc = k_CombineOr(acc, f, CapProp::Linear);
                          }
                          else if (traitsPtr->m_Destructor && !k_IsEnum)
                          {
                              if (const auto k_Pidx = findParamIndex(item.m_Generics, f))
                              {
                                  const uint32_t k_Fl = k_Bf(f, CapProp::Linear);
                                  if (!aborted)
                                  {
                                      acc =
                                          graph->MakeOr(acc, graph->MakeAnd(k_Fl, graph->MakeParamOpt(*k_Pidx, true)));
                                  }
                              }
                          }
                      });
            if (aborted)
            {
                return UINT32_MAX;
            }
            if (traitsPtr->m_Destructor && !IsViewType(item))
            {
                for (size_t i = 0; i < item.m_Generics.size(); ++i)
                {
                    acc = graph->MakeOr(acc, graph->MakeParam(static_cast<uint16_t>(i), CapProp::ReleasedLinear));
                }
            }
            return acc;
        }
        case CapProp::Interior:
        {
            if (traitsPtr->m_InteriorRoot)
            {
                return CapFormulaGraph::k_True;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineOr(acc, f, CapProp::Interior);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::MutableBorrows:
        {
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineOr(acc, f, CapProp::MutableBorrows);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::LoanDrop:
        {
            if (traitsPtr->m_NeverDrops)
            {
                return CapFormulaGraph::k_False;
            }
            if (k_Flags.m_IsAsync && traitsPtr->m_Borrows)
            {
                return CapFormulaGraph::k_True;
            }
            uint32_t acc = CapFormulaGraph::k_False;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineOr(acc, f, CapProp::LoanDrop);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Share:
        {
            if (item.m_NotShare || traitsPtr->m_InteriorRoot)
            {
                return CapFormulaGraph::k_False;
            }
            if constexpr (requires { item.m_AsyncFn; })
            {
                if (item.m_AsyncFn)
                {
                    const auto k_Policy = TaskPolicy(*item.m_AsyncFn);
                    if (k_Policy == "local" || k_Policy == "no_share")
                    {
                        return CapFormulaGraph::k_False;
                    }
                    uint32_t acc = CapFormulaGraph::k_True;
                    for (const auto& p : item.m_AsyncFn->m_Parameters)
                    {
                        acc = k_CombineAnd(acc, p.m_Type, CapProp::Share);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.m_UnsafeShare)
            {
                return k_OverrideFormula(item.m_ShareNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::Share);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Transfer:
        {
            if (item.m_NotTransfer)
            {
                return CapFormulaGraph::k_False;
            }
            if constexpr (requires { item.m_AsyncFn; })
            {
                if (item.m_AsyncFn)
                {
                    const auto k_Policy = TaskPolicy(*item.m_AsyncFn);
                    if (k_Policy == "local")
                    {
                        return CapFormulaGraph::k_False;
                    }
                    uint32_t acc = CapFormulaGraph::k_True;
                    for (const auto& p : item.m_AsyncFn->m_Parameters)
                    {
                        acc = k_CombineAnd(acc, p.m_Type, CapProp::Transfer);
                    }
                    return aborted ? UINT32_MAX : acc;
                }
            }
            if (item.m_UnsafeTransfer)
            {
                return k_OverrideFormula(item.m_TransferNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::Transfer);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::ReloadSafe:
        {
            if (item.m_NotReloadSafe || traitsPtr->m_Borrows || k_Flags.m_IsClosure)
            {
                return CapFormulaGraph::k_False;
            }
            if (item.m_UnsafeReloadSafe)
            {
                return k_OverrideFormula(item.m_ReloadSafeNeeds);
            }
            uint32_t acc = CapFormulaGraph::k_True;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::ReloadSafe);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        case CapProp::Plain:
        {
            if (item.m_NotCopy || k_IsEnum || traitsPtr->m_NeverDrops || traitsPtr->m_Destructor ||
                k_Flags.m_IsCUnion || k_Flags.m_IsCOpaque || k_Flags.m_IsClosure || k_Flags.m_IsAsync ||
                (strictPromises && item.m_PublicSymbol && !IsTupleDecl(item) && !item.m_PromisedPlain))
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::Plain);
                      });
            if (aborted)
            {
                return UINT32_MAX;
            }
            if (strictPromises && item.m_PublicSymbol && !IsTupleDecl(item) && !item.m_PlainNeeds.empty())
            {
                acc = graph->MakeAnd(acc, k_OverrideFormula(item.m_PlainNeeds));
            }
            return acc;
        }
        case CapProp::ZeroValid:
        {
            if (k_IsEnum)
            {
                return CapFormulaGraph::k_False;
            }
            if (k_Flags.m_IsCEnum)
            {
                return CapFormulaGraph::k_True;
            }
            if (traitsPtr->m_NeverDrops || traitsPtr->m_Destructor || k_Flags.m_IsCOpaque || k_Flags.m_IsClosure ||
                k_Flags.m_IsAsync)
            {
                return CapFormulaGraph::k_False;
            }
            uint32_t acc = CapFormulaGraph::k_True;
            EachField(item,
                      [&](const Type& f)
                      {
                          acc = k_CombineAnd(acc, f, CapProp::ZeroValid);
                      });
            return aborted ? UINT32_MAX : acc;
        }
        }
        return CapFormulaGraph::k_False;
    };

    for (const auto& members : sccs)
    {
        if (!k_CheckCyclicIdentity(members))
        {
            continue;
        }
        std::vector<CapFormulas> working(members.size());
        std::unordered_map<const void*, const CapFormulas*> sccOverrides;
        sccOverrides.reserve(members.size());
        for (size_t mi = 0; mi < members.size(); ++mi)
        {
            working[mi].m_Valid = true;
            working[mi].m_Graph = graph;
            for (size_t p = 0; p < k_CapPropCount; ++p)
            {
                working[mi].m_Props[p] =
                    IsUniversalProp(static_cast<CapProp>(p)) ? CapFormulaGraph::k_True : CapFormulaGraph::k_False;
            }
            sccOverrides.emplace(tmpls[members[mi]].m_DeclPtr, &working[mi]);
        }
        bool ok = true;
        bool changed = true;
        for (size_t iter = 0; changed && iter < 128; ++iter)
        {
            changed = false;
            for (size_t mi = 0; mi < members.size(); ++mi)
            {
                const auto& tmpl = tmpls[members[mi]];
                std::visit(
                    [&](auto* item)
                    {
                        std::array<uint32_t, k_CapPropCount> next = working[mi].m_Props;
                        // Evaluate LinearRoot first, then remaining props.
                        const auto k_UpdateP = [&](CapProp prop)
                        {
                            const uint32_t k_F = evalTemplateProp(*item, prop, next, sccOverrides);
                            if (k_F == UINT32_MAX)
                            {
                                ok = false;
                                return;
                            }
                            const size_t k_Idx = static_cast<size_t>(prop);
                            if (next[k_Idx] != k_F)
                            {
                                next[k_Idx] = k_F;
                                changed = true;
                            }
                        };
                        k_UpdateP(CapProp::LinearRoot);
                        if (!ok)
                        {
                            return;
                        }
                        for (size_t p = 0; p < k_CapPropCount; ++p)
                        {
                            const auto k_Prop = static_cast<CapProp>(p);
                            if (k_Prop != CapProp::LinearRoot && k_Prop != CapProp::NullableZeroValid)
                            {
                                k_UpdateP(k_Prop);
                                if (!ok)
                                {
                                    return;
                                }
                            }
                        }
                        working[mi].m_Props = next;
                    },
                    items[tmpl.m_EntryId]);
                if (!ok)
                {
                    break;
                }
            }
        }
        if (ok && !changed)
        {
            for (size_t mi = 0; mi < members.size(); ++mi)
            {
                std::visit(
                    [&](auto* item)
                    {
                        item->m_CapFormulas = working[mi];
                    },
                    items[tmpls[members[mi]].m_EntryId]);
            }
        }
    }
}

} // namespace Agni::CapabilityDetail
