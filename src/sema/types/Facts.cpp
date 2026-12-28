#include "sema/types/Facts.hpp"

#include <cstdint>
#include <utility>

#include "ir/TypeStorage.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "sema/body/WorkerContext.hpp"
namespace Agni
{

// Trait-dependent facts of one distinct type, built from its parts' memoized
// facts so a deep alias (`type A4000 = A3999[1]`) costs O(1) per use instead of
// re-walking its tree per level (see ValidateArrayStorage). Valid once traits
// are final. Parameter-dependent types are computed into `ephemeral` and never
// stored in `program.type_facts` so generic bodies cannot share parameter facts
// under the same spelling.
auto LookupTypeFacts(const Program& program, const Type& type, TypeFacts& ephemeral) -> TypeFacts&
{
    if (auto* ctx = g_ActiveBodyCtx)
    {
        const uint64_t k_Key = type.m_Name.MemoKey();
        if (program.m_TypeFacts)
        {
            if (const auto k_Found = program.m_TypeFacts->find(k_Key); k_Found != program.m_TypeFacts->end())
            {
                if (k_Found->second.m_Layout.has_value() && k_Found->second.m_StorageValid &&
                    k_Found->second.m_NominalResults.has_value())
                {
                    return k_Found->second;
                }
                return ctx->m_LocalTypeFacts.emplace(k_Key, k_Found->second).first->second;
            }
        }
        if (const auto k_Found = ctx->m_LocalTypeFacts.find(k_Key); k_Found != ctx->m_LocalTypeFacts.end())
        {
            return k_Found->second;
        }
        TypeFacts elemEphemeral;
        TypeFacts errEphemeral;
        const TypeFacts* element = type.m_Element && type.m_Form != Type::Form::Named
                                       ? &LookupTypeFacts(program, *type.m_Element, elemEphemeral)
                                       : nullptr;
        const TypeFacts* error = type.m_Error && type.m_Form == Type::Form::Result
                                     ? &LookupTypeFacts(program, *type.m_Error, errEphemeral)
                                     : nullptr;
        TypeFacts facts;
        facts.m_Name = type.m_Name;
        facts.m_Caps = Caps::Combine(type, element ? &element->m_Caps : nullptr, error ? &error->m_Caps : nullptr);
        facts.m_ParameterFree = type.m_Form != Type::Form::Parameter && (!element || element->m_ParameterFree) &&
                                (!error || error->m_ParameterFree) &&
                                (type.m_Form != Type::Form::Named || !type.m_Traits || !type.m_Traits->m_Parametric);
        if (!facts.m_ParameterFree || ctx->m_InstanceNesting > 0 || !program.m_TraitsFinal)
        {
            ephemeral = std::move(facts);
            return ephemeral;
        }
        return ctx->m_LocalTypeFacts.emplace(k_Key, std::move(facts)).first->second;
    }
    auto& memo = *program.m_TypeFacts;
    if (const auto k_Found = memo.find(type.m_Name.MemoKey()); k_Found != memo.end())
    {
        return k_Found->second;
    }
    TypeFacts elemEphemeral;
    TypeFacts errEphemeral;
    const TypeFacts* element = type.m_Element && type.m_Form != Type::Form::Named
                                   ? &LookupTypeFacts(program, *type.m_Element, elemEphemeral)
                                   : nullptr;
    const TypeFacts* error = type.m_Error && type.m_Form == Type::Form::Result
                                 ? &LookupTypeFacts(program, *type.m_Error, errEphemeral)
                                 : nullptr;
    TypeFacts facts;
    facts.m_Name = type.m_Name;
    facts.m_Caps = Caps::Combine(type, element ? &element->m_Caps : nullptr, error ? &error->m_Caps : nullptr);
    facts.m_ParameterFree = type.m_Form != Type::Form::Parameter && (!element || element->m_ParameterFree) &&
                            (!error || error->m_ParameterFree) &&
                            (type.m_Form != Type::Form::Named || !type.m_Traits || !type.m_Traits->m_Parametric);
    // A nested argument check can ask about an unfinished sibling or a
    // wrapper containing it. Existing hits predate this group. Publish
    // new entries only after the outer instance has finished resolving.
    if (!facts.m_ParameterFree || program.m_InstanceNesting > 0 || !program.m_TraitsFinal)
    {
        ephemeral = std::move(facts);
        return ephemeral;
    }
    return memo.emplace(type.m_Name.MemoKey(), std::move(facts)).first->second;
}
auto TypeCapabilities(const Program& program, const Type& type) -> Caps
{
    if (program.m_TypeFacts && program.m_TraitsFinal &&
        (g_ActiveBodyCtx ? g_ActiveBodyCtx->m_InstanceNesting : program.m_InstanceNesting) == 0)
    {
        TypeFacts ephemeral;
        return LookupTypeFacts(program, type, ephemeral).m_Caps;
    }
    return type.Caps();
}
// Storage layout through the memo: computed on first need (a reference's
// referent is never laid out for the reference), then O(1).
auto MemoizedLayout(const Program& program, const Type& type) -> StorageLayout
{
    TypeFacts ephemeral;
    auto& facts = LookupTypeFacts(program, type, ephemeral);
    if (!facts.m_Layout)
    {
        bool missing = false;
        const StorageLayout k_Computed = Layout::LayoutStep(
            type,
            [&](const Type& child)
            {
                return MemoizedLayout(program, child);
            },
            [&](const Type& named) -> StorageLayout
            {
                if (auto* ctx = g_ActiveBodyCtx)
                {
                    if (const auto k_Hit = ctx->m_LayoutCache.m_Layouts.find(named.m_Name);
                        k_Hit != ctx->m_LayoutCache.m_Layouts.end())
                    {
                        return k_Hit->second;
                    }
                }
                if (program.m_NominalLayouts)
                {
                    if (const auto k_Hit = program.m_NominalLayouts->find(named.m_Name);
                        k_Hit != program.m_NominalLayouts->end())
                    {
                        return k_Hit->second;
                    }
                }
                missing = true;
                return StorageLayout{};
            });
        if (!missing)
        {
            facts.m_Layout = k_Computed;
        }
        return k_Computed;
    }
    return *facts.m_Layout;
}

// L2.1 (D633): the canonical anonymous tuple structure `t` names, else null.
auto TupleStructure(const Program& program, const Type& t) -> const Structure*
{
    if (t.m_Form != Type::Form::Named || !program.m_Structures || !t.m_Params)
    {
        return nullptr;
    }
    const auto k_Found = program.m_Structures->find(t.m_Name.Str());
    return k_Found != program.m_Structures->end() && k_Found->second->m_Tuple ? k_Found->second : nullptr;
}

} // namespace Agni
