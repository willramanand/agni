#include "sema/types/ArrayStorage.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "diagnostics/Recovery.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// DF.1a (D-DF8): whether `type` is, or by value holds, a `<linear T>` parameter
// of the body being checked: through optional / result / array wrappers and the
// fields of a generic struct or enum instance (the walk of the checker's
// holds_linear; `seen` stops recursive instances). A parameter-free type
// answers from its memoized TypeFacts; a type naming a parameter is walked each
// time, since the same spelling `T` names other parameters elsewhere.
auto HoldsLinearParameter(const Program& program, const Type& type,
                          std::optional<std::unordered_set<std::string_view>>& seen) -> bool
{
    if (type.Pointer() || type.Reference() || type.SignatureLeaf())
    {
        return false;
    }
    if (program.m_TypeFacts)
    {
        // O(1) per distinct parameter-free type (its facts do not depend on the
        // body being checked): Type::contains_linear walks the whole element chain,
        // and ValidateArrayStorage asks this per level of a deep alias (D^3
        // otherwise). Past that, the walk below only finds a parameter or a
        // parametric instance.
        TypeFacts ephemeral;
        const auto& facts = LookupTypeFacts(program, type, ephemeral);
        if (facts.m_ParameterFree)
        {
            return facts.m_Caps.m_Linear; // DF.4a: a `linear struct` value (or one holding it)
        }
    }
    if (type.ContainsLinear())
    {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        const auto* activeParams = ActiveTypeParameters(program);
        return activeParams && std::ranges::any_of(*activeParams,
                                                   [&](const GenericParam& parameter)
                                                   {
                                                       return (parameter.m_Linear || parameter.m_LinearBound) &&
                                                              parameter.m_Type == type;
                                                   });
    }
    if ((type.m_Element && HoldsLinearParameter(program, *type.m_Element, seen)) ||
        (type.m_Error && HoldsLinearParameter(program, *type.m_Error, seen)))
    {
        return true;
    }
    if (type.m_Form != Type::Form::Named || !type.m_Traits || !type.m_Traits->m_Parametric ||
        type.m_Traits->m_NeverDrops)
    {
        return false;
    }
    if (!seen)
    {
        seen.emplace();
    }
    if (!seen->insert(type.m_Name.Str()).second)
    {
        return false;
    }
    // D869: a `<linear T>` argument makes the instance linear, field or no field.
    const auto k_LinearArgument = [&](const auto& instance)
    {
        if (!instance.m_InstanceOf)
        {
            return false;
        }
        const auto& declared = instance.m_InstanceOf->m_Generics;
        for (size_t i = 0; i < declared.size() && i < instance.m_InstanceArgs.size(); ++i)
        {
            if (declared[i].m_Linear && HoldsLinearParameter(program, instance.m_InstanceArgs[i], seen))
            {
                return true;
            }
        }
        return false;
    };
    if (program.m_Structures)
    {
        if (const auto k_Structure = program.m_Structures->find(type.m_Name);
            k_Structure != program.m_Structures->end())
        {
            // Only capture fields own values in a generated closure.
            if (!k_Structure->second->m_Closure && k_LinearArgument(*k_Structure->second))
            {
                return true;
            }
            for (const auto& field : k_Structure->second->m_Fields)
            {
                if (HoldsLinearParameter(program, field.m_Type, seen))
                {
                    return true;
                }
            }
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Enumeration = program.m_Enumerations->find(type.m_Name);
            k_Enumeration != program.m_Enumerations->end())
        {
            if (k_LinearArgument(*k_Enumeration->second))
            {
                return true;
            }
            for (const auto& variant : k_Enumeration->second->m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    if (HoldsLinearParameter(program, field.m_Type, seen))
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}
} // namespace
auto HoldsLinearParameter(const Program& program, const Type& type) -> bool
{
    std::optional<std::unordered_set<std::string_view>> seen;
    return HoldsLinearParameter(program, type, seen);
}
// E0901 for an array whose element holds a `<linear T>` parameter, anywhere
// inside `type`.
void RejectLinearArrays(const Program& program, Source& source, const Type& type, Span span)
{
    if (!UninitLinearArrayScope::Enabled() && type.m_Form == Type::Form::Array &&
        HoldsLinearParameter(program, *type.m_Element))
    {
        RecordThreadStop(source, "E0901", "arrays of linear elements are not implemented yet", span);
        return;
    }
    if (type.m_Element)
    {
        RejectLinearArrays(program, source, *type.m_Element, span);
        if (HasThreadBail())
        {
            return;
        }
    }
    if (type.m_Error)
    {
        RejectLinearArrays(program, source, *type.m_Error, span);
    }
}
namespace
{
// A result belongs at its handling site, never in an indexed slot (D-DF8).
void CheckArrayResult(const Program& program, Source& source, const Type& type, Span span)
{
    if (!g_ActiveBodyCtx && !program.m_TypeFacts)
    {
        program.m_TypeFacts = std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
    }
    TypeFacts ephemeral;
    if (LookupTypeFacts(program, *type.m_Element, ephemeral).m_Caps.m_Results)
    {
        RecordThreadStop(source, "E0301",
                         "an array element cannot hold a result: handle each "
                         "result where it is made",
                         span);
        return;
    }
}

} // namespace
// Signature instances already have layouts. Check just the Result rule
// on their substituted fields, following the same wrappers as storage
// validation. Each nominal record is visited separately, never through
// a recursive owner.
void CheckFieldArrays(const Program& program, Source& source, const Type& type, Span span)
{
    for (const Type* part = &type; part; part = part->m_Element.get())
    {
        if (part->m_Form == Type::Form::Array)
        {
            CheckArrayResult(program, source, *part, span);
            if (HasThreadBail())
            {
                return;
            }
        }
        if (part->m_Error)
        {
            CheckFieldArrays(program, source, *part->m_Error, span);
            if (HasThreadBail())
            {
                return;
            }
        }
    }
}

// Trait-dependent array checks run once nominal traits are settled.
// Memoized per distinct type: a type that passed once is not walked again.
void ValidateArrayStorage(const Program& program, Source& source, const Type& type, Span span)
{
    if (!g_ActiveBodyCtx && !program.m_TypeFacts)
    {
        program.m_TypeFacts = std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
    }
    if (!UninitLinearArrayScope::Enabled() && type.m_Form == Type::Form::Array &&
        HoldsLinearParameter(program, *type.m_Element))
    {
        RecordThreadStop(source, "E0901", "arrays of linear elements are not implemented yet", span);
        return;
    }
    // DF.1b: a view of any other element type is allowed; the per-name memo below
    // would skip the referent array (`Slice<T>` names every `T`), so check it
    // here.
    if (type.Slice() && HoldsLinearParameter(program, *type.m_Element->m_Element))
    {
        RecordThreadStop(source, "E0901", "views of linear elements are not implemented yet", span);
        return;
    }
    TypeFacts ephemeral;
    auto& facts = LookupTypeFacts(program, type, ephemeral);
    if (facts.m_StorageValid)
    {
        return;
    }
    if (type.m_Form == Type::Form::Array)
    {
        CheckArrayResult(program, source, type, span);
        if (HasThreadBail())
        {
            return;
        }
    }
    if (type.m_Element)
    {
        ValidateArrayStorage(program, source, *type.m_Element, span);
        if (HasThreadBail())
        {
            return;
        }
    }
    if (type.m_Error)
    {
        ValidateArrayStorage(program, source, *type.m_Error, span);
        if (HasThreadBail())
        {
            return;
        }
    }
    if (!type.Reference() && type.m_Form != Type::Form::Owner && MemoizedLayout(program, type).m_Size > k_StorageLimit)
    {
        RecordThreadStop(source, "E0002",
                         "implementation limit: a value may occupy at most 1 MiB (" + std::to_string(k_StorageLimit) +
                             " bytes)",
                         span);
        return;
    }
    if (!UninitLinearArrayScope::Enabled())
    {
        facts.m_StorageValid = true; // unordered_map references survive the rehashes above
    }
}

} // namespace Agni
