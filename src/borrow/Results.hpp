#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "associated_projection.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"

namespace Agni::BorrowResults
{
// A call can transfer a duty through storage or a projected type. Keep
// the declaration, not just its name, until all workers have joined.
struct Edge
{
    const GenericParam* m_Callee;
    Function* m_Caller;
    const Expr* m_Call;
};
using Edges = std::vector<Edge>;

struct Slot
{
    GenericParam* m_Owner;
    std::string m_Member;

    auto Require(const Function* target = nullptr, size_t parameter = 0, const Type* wrapper = nullptr) const -> bool
    {
        if (m_Member.empty())
        {
            return !std::exchange(m_Owner->m_RequiresResultFree, true);
        }
        auto& members = m_Owner->m_ResultMembers;
        ResultMember requirement{m_Member, target, parameter};
        if (wrapper)
        {
            requirement.m_Wrapper = *wrapper;
        }
        if (std::ranges::find(members, requirement) != members.end())
        {
            return false;
        }
        members.push_back(std::move(requirement));
        return true;
    }
};

// Intern both T and T.Item in a function-local table. Borrow facts
// refer to these slots by index, including at a nested early exit.
class Storage
{
protected:
    const Program& m_Program;
    Function& m_Function;
    void (*m_Charge)(uint64_t);
    using Slots = std::vector<size_t>;
    mutable std::unordered_map<std::string, Slots> m_Cache;
    mutable std::vector<Slot> m_Declarations;

    // Follow only storage. An optional or owner carries its payload. A
    // callback signature and a raw pointer do not. Named types contribute
    // fields, including captures, never phantom arguments.
    static auto Payload(const Type& type) -> const Type&
    {
        const auto* t = &type;
        while (t->m_Form == Type::Form::Optional || t->m_Form == Type::Form::Owner)
        {
            t = t->m_Element.get();
        }
        return *t;
    }
    void Fields(const Type& t, std::vector<const Type*>& work) const
    {
        const auto k_Append = [&](const auto& members)
        {
            m_Charge(members.size());
            for (const auto& field : members)
            {
                work.push_back(&field.m_Type);
            }
        };
        if (t.m_Traits && t.m_Traits->m_Enumeration)
        {
            for (const auto& v : m_Program.m_Enumerations->at(t.m_Name)->m_Variants)
            {
                k_Append(v.m_Fields);
            }
        }
        else if (t.m_Form == Type::Form::Named)
        {
            if (const auto k_S = m_Program.m_Structures->find(t.m_Name); k_S != m_Program.m_Structures->end())
            {
                k_Append(k_S->second->m_Fields);
            }
        }
    }
    static auto OpenNamed(const Type& t) -> bool
    {
        return t.m_Form == Type::Form::Named && t.m_Traits && t.m_Traits->m_Parametric;
    }
    [[nodiscard]]
    auto LookupSlots(const Type& type) const -> const Slots&
    {
        static const Slots k_Empty;
        if (m_Declarations.empty())
        {
            return k_Empty;
        }
        const Type& root = Payload(type);
        if (root.m_Form != Type::Form::Parameter && !OpenNamed(root))
        {
            return k_Empty;
        }
        // A name on a parameter is local to its declaration, even when
        // multiple functions use the same spelling.
        if (root.m_Form == Type::Form::Parameter)
        {
            const auto& name = root.m_Name.Str();
            if (const auto k_Found = m_Cache.find(name); k_Found != m_Cache.end())
            {
                if (k_Found->second.size() != 1)
                {
                    return k_Empty;
                }
                const auto& slot = m_Declarations[k_Found->second.front()];
                return slot.m_Owner->m_Type.m_ParameterScope == root.m_ParameterScope ? k_Found->second : k_Empty;
            }
            const auto k_Parts = projection_parts(root);
            if (!k_Parts)
            {
                return k_Empty;
            }
            const auto k_Base = m_Cache.find(k_Parts->first);
            if (k_Base == m_Cache.end() || k_Base->second.size() != 1)
            {
                return k_Empty;
            }
            auto* owner = m_Declarations[k_Base->second.front()].m_Owner;
            if (owner->m_Type.m_ParameterScope != root.m_ParameterScope)
            {
                return k_Empty;
            }
            const auto k_Index = m_Declarations.size();
            m_Declarations.push_back({owner, k_Parts->second});
            return m_Cache.emplace(name, Slots{k_Index}).first->second;
        }
        auto [entry, added] = m_Cache.try_emplace(root.m_Name.Str());
        auto& result = entry->second;
        if (!added)
        {
            return result;
        }
        std::vector<const Type*> work{&root};
        std::unordered_set<std::string_view> seen;
        while (!work.empty())
        {
            if (BorrowInternal::BorrowAborted())
            {
                return result;
            }
            const Type& t = Payload(*work.back());
            work.pop_back();
            m_Charge(1);
            if (BorrowInternal::BorrowAborted())
            {
                return result;
            }
            if (t.m_Form == Type::Form::Parameter)
            {
                for (const size_t k_Slot : LookupSlots(t))
                {
                    result.push_back(k_Slot);
                }
            }
            else if (OpenNamed(t) && seen.insert(t.m_Name.Str()).second)
            {
                Fields(t, work);
            }
        }
        std::ranges::sort(result);
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }

public:
    Storage(const Program& program, Function& function, bool enabled, void (*charge)(uint64_t))
        : m_Program(program), m_Function(function), m_Charge(charge)
    {
        if (enabled)
        {
            for (auto& p : function.m_Generics)
            {
                m_Cache.emplace(p.m_Name, Slots{m_Declarations.size()});
                m_Declarations.push_back({&p, {}});
            }
        }
    }
    [[nodiscard]]
    auto MayStoreResult(const Type& type) const -> bool
    {
        return type.ContainsResult() || !LookupSlots(type).empty();
    }
    template <typename Visit>
    void Each(const Type& type, Visit visit) const
    {
        for (const size_t k_I : LookupSlots(type))
        {
            visit(m_Declarations[k_I]);
        }
    }
    // Unlike a result obligation, a mutable loan matters even behind a shared
    // reference. Follow actual fields and skip phantom arguments.
    template <typename Visit>
    auto Borrowed(const Type& type, Visit visit) const -> bool
    {
        std::vector<const Type*> work{&type};
        std::unordered_set<std::string_view> seen;
        while (!work.empty())
        {
            if (BorrowInternal::BorrowAborted())
            {
                return false;
            }
            const Type& t = *work.back();
            work.pop_back();
            m_Charge(1);
            if (BorrowInternal::BorrowAborted())
            {
                return false;
            }
            if (!t.ContainsBorrow())
            {
                continue;
            }
            if (t.m_Form == Type::Form::Parameter)
            {
                const auto& found = LookupSlots(t);
                if (found.empty())
                {
                    return false;
                }
                for (const size_t k_Index : found)
                {
                    if (!m_Declarations[k_Index].m_Member.empty())
                    {
                        return false;
                    }
                    visit(*m_Declarations[k_Index].m_Owner);
                }
            }
            else if (OpenNamed(t) && seen.insert(t.m_Name.Str()).second)
            {
                Fields(t, work);
            }
            else if (t.m_Element)
            {
                work.push_back(t.m_Element.get());
                if (t.m_Error)
                {
                    work.push_back(t.m_Error.get());
                }
            }
        }
        return true;
    }
};

// Publish only complete ownership walks, never a partial sparse attempt.
class Body : private Storage
{
    Edges* m_Output;
    std::unordered_set<std::string_view> m_StorageSeen;
    std::vector<bool> m_Required;
    std::unordered_set<const Expr*> m_SeenSites;
    Edges m_Edges;

public:
    Body(const Program& program, Function& function, Edges* output, void (*charge)(uint64_t))
        : BorrowResults::Storage(program, function, output != nullptr, charge), m_Output(output)
    {
    }
    [[nodiscard]]
    auto Tracks(const Type& type) const -> bool
    {
        return type.ContainsObligation() || !LookupSlots(type).empty();
    }
    using BorrowResults::Storage::MayStoreResult;
    // Arrays cannot contain a result even if their owner is later moved
    // or discarded. Check open layouts where the concrete rule is opaque.
    void Storage(const Type& type)
    {
        if (!m_Output || m_Function.m_Generics.empty() || (!type.m_Element && !OpenNamed(type)))
        {
            return;
        }
        std::vector<const Type*> work{&type};
        while (!work.empty())
        {
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            const auto& t = *work.back();
            work.pop_back();
            m_Charge(1);
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            if ((t.m_Element || OpenNamed(t)) && !m_StorageSeen.insert(t.m_Name.Str()).second)
            {
                continue;
            }
            if (t.m_Form == Type::Form::Array)
            {
                Abandon(*t.m_Element);
            }
            if (t.m_Element)
            {
                work.push_back(t.m_Element.get());
            }
            if (t.m_Error)
            {
                work.push_back(t.m_Error.get());
            }
            if (OpenNamed(t))
            {
                Fields(t, work);
            }
        }
    }
    template <class Set>
    void Hold(const Type& type, Set& held) const
    {
        for (const size_t k_I : LookupSlots(type))
        {
            held.Insert(static_cast<int>(k_I));
        }
    }
    void Abandon(size_t slot)
    {
        if (slot >= m_Required.size())
        {
            m_Required.resize(m_Declarations.size());
        }
        m_Required[slot] = true;
    }
    void Abandon(const Type& type)
    {
        for (const size_t k_I : LookupSlots(type))
        {
            Abandon(k_I);
        }
    }
    // A by-value pattern handles a result's tag. Its ignored payloads
    // still need the same checks as explicit concrete patterns. Do this
    // once per match, including variants absent on the current flow path.
    void Match(const Expr& e)
    {
        const auto& type = e.m_Args[0]->m_Type;
        if (!m_Output || m_Function.m_Generics.empty() || (type.m_Form != Type::Form::Result && !OpenNamed(type)) ||
            !m_SeenSites.insert(&e).second)
        {
            return;
        }
        const auto* enumeration =
            type.m_Traits && type.m_Traits->m_Enumeration ? m_Program.m_Enumerations->at(type.m_Name) : nullptr;
        std::unordered_set<size_t> covered;
        for (const auto& arm : e.m_Arms)
        {
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            m_Charge(1);
            if (arm->m_Wildcard)
            {
                if (!enumeration)
                {
                    Abandon(type);
                    return;
                }
                for (size_t i = 0; i < enumeration->m_Variants.size(); ++i)
                {
                    if (BorrowInternal::BorrowAborted())
                    {
                        return;
                    }
                    m_Charge(1);
                    if (!covered.contains(i))
                    {
                        for (const auto& field : enumeration->m_Variants[i].m_Fields)
                        {
                            if (BorrowInternal::BorrowAborted())
                            {
                                return;
                            }
                            m_Charge(1);
                            Abandon(field.m_Type);
                        }
                    }
                }
                // Even a guarded catch-all may drop any remaining payload.
                return;
            }
            // For nested and structural patterns the checker already
            // records every ignored parametric field for cleanup.
            for (const auto& drop : arm->m_DropPaths)
            {
                if (BorrowInternal::BorrowAborted())
                {
                    return;
                }
                m_Charge(1);
                Abandon(drop.second);
            }
            if (!enumeration)
            {
                continue;
            }
            if (!arm->m_Guard && arm->m_FieldTests.empty())
            {
                covered.insert(arm->m_VariantIndex);
            }
            if (!arm->m_PayloadPatterns.empty())
            {
                continue;
            }
            // Simple variant patterns carry only their named fields.
            // A negative symbol denotes an explicit underscore.
            const auto& fields = enumeration->m_Variants[arm->m_VariantIndex].m_Fields;
            m_Charge(arm->m_Symbols.size() + fields.size());
            std::vector<bool> bound(fields.size());
            for (size_t i = 0; i < arm->m_Symbols.size(); ++i)
            {
                if (arm->m_Symbols[i] >= 0)
                {
                    bound[arm->m_FieldIndices[i]] = true;
                }
            }
            for (size_t i = 0; i < fields.size(); ++i)
            {
                if (!bound[i])
                {
                    Abandon(fields[i].m_Type);
                }
            }
        }
    }
    void Call(const Expr& e)
    {
        if (!m_Output || !e.m_InstanceCall || !e.m_InstanceCall->m_Generic)
        {
            return;
        }
        const auto& call = *e.m_InstanceCall;
        if (m_SeenSites.contains(&e))
        {
            return;
        }
        const auto& params = call.m_Generic->m_Generics;
        for (size_t i = 0; i < params.size() && i < call.m_Args.size(); ++i)
        {
            const auto& arg = call.m_Args[i];
            Storage(arg);
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            // An empty reader can return a result from I.Item.
            if (MayStoreResult(arg) ||
                (params[i].m_Ref && arg.ContainsBorrow() &&
                 (!m_Function.m_Generics.empty() || arg.ContainsMutableBorrow())) ||
                std::ranges::any_of(params[i].m_Interfaces,
                                    [](const auto& bound)
                                    {
                                        return bound.second && !bound.second->m_Types.empty();
                                    }))
            {
                m_SeenSites.insert(&e);
                m_Charge(1);
                m_Edges.push_back({&params[i], &m_Function, &e});
            }
        }
    }
    void Publish(Source& source)
    {
        if (!m_Output)
        {
            return;
        }
        for (auto& p : m_Function.m_Generics)
        {
            p.m_RequiresResultFree = false;
            p.m_RequiresSharedBorrows = false;
            p.m_ResultMembers.clear();
        }
        const auto& result = m_Function.m_Result;
        if (!m_Function.m_Generics.empty() && result.m_Form == Type::Form::SharedReference &&
            result.m_Element->m_Form == Type::Form::Named && result.m_Element->RefStruct() && !m_Function.m_CarriedView)
        {
            if (!Borrowed(*result.m_Element,
                          [](GenericParam& param)
                          {
                              param.m_RequiresSharedBorrows = true;
                          }))
            {
                if (BorrowInternal::BorrowAborted())
                {
                    return;
                }
                BorrowInternal::FailBorrowRule(source, diagnostic_rules::generic_carrier, m_Function.m_Span,
                                               "cannot prove that a field carries only shared borrows in a "
                                               "returned reference",
                                               "declare-result",
                                               "Return a shared view whose field types carry only shared loans.", {},
                                               {{"contract", diagnostic_rules::signature(m_Function),
                                                 "this generic result needs a shared-only borrow proof"}});
                return;
            }
        }
        for (size_t i = 0; i < m_Required.size(); ++i)
        {
            if (m_Required[i])
            {
                m_Declarations[i].Require();
            }
        }
        m_Output->insert(m_Output->end(), m_Edges.begin(), m_Edges.end());
    }
};

inline auto ResolveMember(Program& program, const GenericParam& owner, Type actual, std::string_view path,
                          void (*charge)(uint64_t)) -> std::optional<Type>
{
    const auto k_Step = [&](const GenericParam& bound, const Type& receiver, const std::string& name)
    {
        if (receiver.m_Form == Type::Form::Parameter)
        {
            return projection_type(receiver, name);
        }
        return project_associated(program, bound, receiver, projection_type(owner.m_Type, name));
    };
    return project_members(owner, std::move(actual), path, k_Step, charge);
}

// A projection can occur anywhere inside a wrapper, even in a phantom
// argument. Walk the type expression separately from storage.
// Discovery and substitution use exactly the same edges. Shared subgraphs
// finish once, and a back edge cannot grow the stack or the worklist.
class WrapperExpression
{
    Program& m_Program;
    std::vector<const Type*> m_Order;

    template <class Visit>
    void Children(const Type& t, Visit visit) const
    {
        if (t.m_Form == Type::Form::Named)
        {
            if (t.m_Traits && t.m_Traits->m_Parametric)
            {
                const auto& args = t.m_Traits->m_Enumeration ? m_Program.m_Enumerations->at(t.m_Name)->m_InstanceArgs
                                                             : m_Program.m_Structures->at(t.m_Name)->m_InstanceArgs;
                for (const auto& arg : args)
                {
                    visit(arg);
                }
            }
            return;
        }
        if (t.m_Params)
        {
            for (const auto& arg : *t.m_Params)
            {
                visit(arg);
            }
        }
        if (t.m_Element)
        {
            visit(*t.m_Element);
        }
        if (t.m_Error)
        {
            visit(*t.m_Error);
        }
    }

public:
    explicit WrapperExpression(Program& program) : m_Program(program)
    {
    }
    auto Collect(const Type& root, void (*charge)(uint64_t)) -> bool
    {
        std::vector<std::pair<const Type*, bool>> work{{&root, false}};
        std::unordered_map<const Type*, bool> finished;
        while (!work.empty())
        {
            if (BorrowInternal::BorrowAborted())
            {
                return false;
            }
            const auto [k_Node, k_Closing] = work.back();
            work.pop_back();
            charge(1);
            if (k_Closing)
            {
                finished.at(k_Node) = true;
                m_Order.push_back(k_Node);
                continue;
            }
            const auto [k_Entry, k_Fresh] = finished.try_emplace(k_Node, false);
            if (!k_Fresh)
            {
                if (!k_Entry->second)
                {
                    return false;
                }
                continue;
            }
            work.emplace_back(k_Node, true);
            Children(*k_Node,
                     [&](const Type& arg)
                     {
                         charge(1);
                         work.emplace_back(&arg, false);
                     });
        }
        return true;
    }
    // Keep the edge for the argument that supplied the member. With
    // one open slot even a concrete override travels through that slot.
    auto Projection(const Type* member = nullptr) const -> const Type*
    {
        const Type* single = nullptr;
        bool independent = false;
        for (const Type* arg : m_Order)
        {
            if (arg->m_Form != Type::Form::Parameter)
            {
                continue;
            }
            if (!projection_parts(*arg))
            {
                independent = true;
                continue;
            }
            if (member && member->m_Form == Type::Form::Parameter &&
                arg->m_ParameterScope == member->m_ParameterScope &&
                (*member == *arg || member->m_Name.Str().starts_with(arg->m_Name.Str() + ".")))
            {
                return arg;
            }
            if (single && (*single != *arg || single->m_ParameterScope != arg->m_ParameterScope))
            {
                independent = true;
            }
            single = arg;
        }
        return independent ? nullptr : single;
    }
    [[nodiscard]]
    auto Substitute(const GenericParam& owner, const std::string& member, const Type& value) const -> Type
    {
        const auto k_Name = owner.m_Name + "." + member;
        std::unordered_map<const Type*, Type> changed;
        const auto k_Map = [&](const Type& arg) -> const Type&
        {
            const auto k_Found = changed.find(&arg);
            return k_Found == changed.end() ? arg : k_Found->second;
        };
        for (const Type* t : m_Order)
        {
            if (t->m_Form == Type::Form::Parameter)
            {
                if (t->m_ParameterScope == owner.m_Type.m_ParameterScope && t->m_Name == k_Name)
                {
                    changed.emplace(t, value);
                }
                continue;
            }
            bool rebuild = false;
            Children(*t,
                     [&](const Type& arg)
                     {
                         rebuild |= changed.contains(&arg);
                     });
            if (!rebuild)
            {
                continue;
            }
            if (t->m_Form == Type::Form::Named)
            {
                changed.emplace(t, substitute_instance_type(m_Program, *t, k_Map));
            }
            else if (t->SignatureLeaf())
            {
                changed.emplace(t, t->MapSignature(k_Map));
            }
            else if (t->m_Form == Type::Form::Tuple)
            {
                std::vector<Type> elements;
                for (const auto& arg : *t->m_Params)
                {
                    elements.push_back(k_Map(arg));
                }
                changed.emplace(t, Type::Tuple(std::move(elements)));
            }
            else if (t->m_Form == Type::Form::Result)
            {
                changed.emplace(t, Type::Result(k_Map(*t->m_Element), k_Map(*t->m_Error)));
            }
            else if (t->m_Form == Type::Form::Array)
            {
                changed.emplace(t, rebuild_array_type(k_Map(*t->m_Element), *t));
            }
            else
            {
                changed.emplace(t, Type::Compose(t->m_Form, k_Map(*t->m_Element)));
            }
        }
        return k_Map(*m_Order.back());
    }
};

// A call through T.Inner can turn I.Item into T.Inner.Item. Keep the
// forwarding edge instead of concatenating an unbounded path for recursive
// calls. Each concrete use follows that edge once per distinct receiver.
// Projection may specialize a named type, so run after workers have joined.
inline void Validate(Program& program, const std::vector<Edges>& units, void (*charge)(uint64_t))
{
    struct Use
    {
        const Edge* m_Root;
        const Function* m_Target;
        size_t m_Parameter;
        Type m_Argument;
        std::string m_Prefix;
        size_t m_Depth;
        [[nodiscard]]
        auto Owner() const -> const GenericParam&
        {
            return m_Target->m_Generics[m_Parameter];
        }
    };
    std::deque<Use> uses;
    std::unordered_map<const GenericParam*, std::vector<const Use*>> callers;
    std::deque<std::pair<const Use*, ResultMember>> work;
    const auto k_AddUse = [&](Use entry)
    {
        const auto& use = uses.emplace_back(std::move(entry));
        const auto& owner = use.Owner();
        charge(1 + owner.m_ResultMembers.size());
        callers[&owner].push_back(&use);
        if (owner.m_RequiresResultFree)
        {
            work.emplace_back(&use, ResultMember{});
        }
        for (const auto& member : owner.m_ResultMembers)
        {
            work.emplace_back(&use, member);
        }
    };
    for (const auto& edges : units)
    {
        if (BorrowInternal::BorrowAborted())
        {
            return;
        }
        for (const auto& edge : edges)
        {
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            const auto& call = *edge.m_Call->m_InstanceCall;
            const auto k_Index = static_cast<size_t>(edge.m_Callee - call.m_Generic->m_Generics.data());
            k_AddUse({&edge, call.m_Generic, k_Index, call.m_Args[k_Index], {}, 0});
        }
    }
    std::unordered_map<Function*, Storage> bindings;
    // A wrapper need not return the reference itself. Propagate shared-only
    // requirements along call edges until every caller, including cycles,
    // settles.
    std::deque<const Use*> shared;
    std::unordered_set<const Edge*> invalidBorrows;
    for (const auto& use : uses)
    {
        if (use.Owner().m_RequiresSharedBorrows)
        {
            shared.push_back(&use);
        }
    }
    while (!shared.empty())
    {
        if (BorrowInternal::BorrowAborted())
        {
            return;
        }
        const auto* use = shared.front();
        shared.pop_front();
        charge(1);
        const auto* edge = use->m_Root;
        if (use->m_Argument.ContainsMutableBorrow())
        {
            invalidBorrows.insert(edge);
            continue;
        }
        const auto& storage =
            bindings.try_emplace(edge->m_Caller, program, *edge->m_Caller, true, charge).first->second;
        const bool k_Known = storage.Borrowed(use->m_Argument,
                                              [&](GenericParam& param)
                                              {
                                                  if (!std::exchange(param.m_RequiresSharedBorrows, true))
                                                  {
                                                      const auto& incoming = callers[&param];
                                                      charge(incoming.size());
                                                      shared.insert(shared.end(), incoming.begin(), incoming.end());
                                                  }
                                              });
        if (BorrowInternal::BorrowAborted())
        {
            return;
        }
        if (!k_Known)
        {
            invalidBorrows.insert(edge);
        }
    }
    std::unordered_map<const Edge*, std::pair<std::string, Type>> failures;
    std::unordered_set<const Edge*> excessive;
    std::unordered_set<const Edge*> unresolved;
    std::set<std::tuple<const Edge*, const GenericParam*, std::string, std::string>> visited;
    while (!work.empty())
    {
        if (BorrowInternal::BorrowAborted())
        {
            return;
        }
        auto [use, requirement] = std::move(work.front());
        work.pop_front();
        charge(1 + requirement.m_Name.size());
        const auto* edge = use->m_Root;
        const auto k_Propagate =
            [&](const Type& type, const Function* target, size_t parameter, const Type* wrapper = nullptr)
        {
            if (edge->m_Caller->m_Generics.empty())
            {
                return;
            }
            const auto& storage =
                bindings.try_emplace(edge->m_Caller, program, *edge->m_Caller, true, charge).first->second;
            storage.Each(type,
                         [&](const Slot& slot)
                         {
                             charge(1 + slot.m_Owner->m_ResultMembers.size());
                             if (slot.Require(target, parameter, wrapper))
                             {
                                 charge(callers[slot.m_Owner].size());
                                 for (const auto* incoming : callers[slot.m_Owner])
                                 {
                                     work.emplace_back(incoming, slot.m_Member.empty()
                                                                     ? ResultMember{}
                                                                     : slot.m_Owner->m_ResultMembers.back());
                                 }
                             }
                         });
        };
        if (std::ranges::count(requirement.m_Name, '.') >= 256)
        {
            excessive.insert(edge);
            continue;
        }
        if (!requirement.m_Name.empty() && projection_parts(use->m_Argument))
        {
            k_Propagate(use->m_Argument, use->m_Target, use->m_Parameter);
            continue;
        }
        WrapperExpression argument(program);
        if (!requirement.m_Name.empty() && use->m_Argument.m_Form == Type::Form::Named && use->m_Argument.m_Traits &&
            use->m_Argument.m_Traits->m_Parametric)
        {
            if (!argument.Collect(use->m_Argument, charge))
            {
                if (BorrowInternal::BorrowAborted())
                {
                    return;
                }
                unresolved.insert(edge);
                continue;
            }
            if (const auto* inner = argument.Projection())
            {
                k_Propagate(*inner, use->m_Target, use->m_Parameter, &use->m_Argument);
                continue;
            }
        }
        const auto& owner = use->Owner();
        auto resolved = ResolveMember(program, owner, use->m_Argument, requirement.m_Name, charge);
        if (!resolved)
        {
            unresolved.insert(edge);
            continue;
        }
        if (const auto* inner = argument.Projection(&*resolved))
        {
            k_Propagate(*inner, use->m_Target, use->m_Parameter, &use->m_Argument);
            continue;
        }
        if (requirement.m_Wrapper)
        {
            WrapperExpression wrapper(program);
            if (!wrapper.Collect(*requirement.m_Wrapper, charge))
            {
                unresolved.insert(edge);
                continue;
            }
            *resolved = wrapper.Substitute(owner, requirement.m_Name, *resolved);
        }
        const auto& actual = *resolved;
        const auto k_Path = use->m_Prefix.empty() || requirement.m_Name.empty()
                                ? use->m_Prefix + requirement.m_Name
                                : use->m_Prefix + "." + requirement.m_Name;
        if (requirement.m_Target)
        {
            const auto* next = &requirement.m_Target->m_Generics[requirement.m_Parameter];
            charge(actual.m_Name.Str().size() + k_Path.size());
            if (visited.emplace(edge, next, actual.m_Name.Str(), actual.m_ParameterScope.Str()).second)
            {
                // As with generic instances, bound a recurrence that grows a
                // fresh receiver on every step even with work metering off.
                if (use->m_Depth >= 256)
                {
                    excessive.insert(edge);
                    continue;
                }
                k_AddUse({edge, requirement.m_Target, requirement.m_Parameter, actual, k_Path, use->m_Depth + 1});
            }
        }
        else if (actual.ContainsResult())
        {
            failures.try_emplace(edge, k_Path, actual);
        }
        else
        {
            k_Propagate(actual, nullptr, 0);
        }
    }
    if (BorrowInternal::BorrowAborted())
    {
        return;
    }
    for (const size_t k_U : program.m_Order)
    {
        auto& source = *program.m_Units[k_U]->m_Source;
        const Expr* last = nullptr;
        for (const auto& edge : units[k_U])
        {
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
            if (edge.m_Call != last && invalidBorrows.contains(&edge))
            {
                last = edge.m_Call;
                BorrowInternal::RecoverBorrow(source,
                                              [&]
                                              {
                                                  BorrowInternal::FailBorrowRule(
                                                      source, diagnostic_rules::carrier_argument, edge.m_Call->m_Span,
                                                      "a returned shared reference to a ref struct or ref enum "
                                                      "requires only shared borrows in '" +
                                                          edge.m_Callee->m_Name + "'",
                                                      "instantiate",
                                                      "Choose a type argument with only shared borrows, including its "
                                                      "nested fields. Copy alone does not establish that property.",
                                                      edge.m_Callee->m_Name,
                                                      {{"expression", edge.m_Call->m_Span,
                                                        "this call instantiates a shared-only borrow requirement"}});
                                              });
                if (BorrowInternal::BorrowAborted())
                {
                    return;
                }
                continue;
            }
            const auto k_Failure = failures.find(&edge);
            if (edge.m_Call == last ||
                (k_Failure == failures.end() && !excessive.contains(&edge) && !unresolved.contains(&edge)))
            {
                continue;
            }
            last = edge.m_Call;
            BorrowInternal::RecoverBorrow(
                source,
                [&]
                {
                    if (k_Failure == failures.end() && unresolved.contains(&edge))
                    {
                        BorrowInternal::FailBorrow(source, "E0301", "cannot resolve the bound of a projected result",
                                                   edge.m_Call->m_Span);
                        return;
                    }
                    if (k_Failure == failures.end())
                    {
                        BorrowInternal::FailBorrow(source, "E0002",
                                                   "generic result obligations exceed 256 projected calls",
                                                   edge.m_Call->m_Span);
                        return;
                    }
                    const auto& fn = *edge.m_Call->m_InstanceCall->m_Generic;
                    const auto& [k_Member, k_Actual] = k_Failure->second;
                    const auto k_Name = edge.m_Callee->m_Name + (k_Member.empty() ? "" : "." + k_Member);
                    BorrowInternal::FailBorrow(source, "E0301",
                                               "call to '" + fn.m_Name + "' may leave a result in '" + k_Name + "' (" +
                                                   DisplayDiagnosticType(program, k_Actual) +
                                                   ") unhandled. Handle, return or explicitly discard the result",
                                               edge.m_Call->m_Span);
                });
            if (BorrowInternal::BorrowAborted())
            {
                return;
            }
        }
    }
}
} // namespace Agni::BorrowResults
