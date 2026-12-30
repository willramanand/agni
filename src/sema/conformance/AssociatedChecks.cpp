#include "sema/conformance/AssociatedChecks.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/capability/InstanceTraits.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// FR-886: post-traits walk for associated types that hold a linear value
// directly, transitively through fields/variants, or through a `<linear T>`
// parameter/argument (including parametric instances not finalized in traits).
auto AssociatedTypeHoldsLinear(const Program& program, const Type& type,
                               std::optional<std::unordered_set<std::string_view>>& seen) -> bool
{
    if (type.Pointer() || type.Reference() || type.SignatureLeaf())
    {
        return false;
    }
    if (type.ContainsLinear())
    {
        return true;
    }
    if ((type.m_Element && AssociatedTypeHoldsLinear(program, *type.m_Element, seen)) ||
        (type.m_Error && AssociatedTypeHoldsLinear(program, *type.m_Error, seen)))
    {
        return true;
    }
    if (type.m_Form == Type::Form::Tuple && type.m_Params)
    {
        for (const auto& elem : *type.m_Params)
        {
            if (AssociatedTypeHoldsLinear(program, elem, seen))
            {
                return true;
            }
        }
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
    const auto k_LinearArgument = [&](const auto& instance)
    {
        if (!instance.m_InstanceOf)
        {
            return false;
        }
        if constexpr (requires { instance.m_InstanceOf->m_RefStruct; })
        {
            if (instance.m_InstanceOf->m_Closure || instance.m_InstanceOf->m_AsyncFn ||
                instance.m_InstanceOf->m_RefStruct ||
                (instance.m_Type.m_Traits && instance.m_Type.m_Traits->m_NeverDrops) ||
                CapabilityDetail::IsMetaDescriptor(*instance.m_InstanceOf))
            {
                return false;
            }
        }
        else if (instance.m_InstanceOf->m_RefEnum)
        {
            return false;
        }
        const auto& declared = instance.m_InstanceOf->m_Generics;
        for (size_t i = 0; i < declared.size() && i < instance.m_InstanceArgs.size(); ++i)
        {
            if (declared[i].m_Linear && AssociatedTypeHoldsLinear(program, instance.m_InstanceArgs[i], seen))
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
            const auto& structure = *k_Structure->second;
            if ((structure.m_Type.m_Traits && structure.m_Type.m_Traits->m_NeverDrops) ||
                CapabilityDetail::IsMetaDescriptor(structure))
            {
                return false;
            }
            if (k_LinearArgument(structure))
            {
                return true;
            }
            for (const auto& field : structure.m_Fields)
            {
                if (AssociatedTypeHoldsLinear(program, field.m_Type, seen))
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
            const auto& enumeration = *k_Enumeration->second;
            if (k_LinearArgument(enumeration))
            {
                return true;
            }
            for (const auto& variant : enumeration.m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    if (AssociatedTypeHoldsLinear(program, field.m_Type, seen))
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

auto AssociatedChecks::CheckBounds(Program& program) -> SemaBailKind
{
    SemaBailKind bail = SemaBailKind::None;
    for (const auto& b : m_Bounds)
    {
        const auto k_Outcome = RecoverNonThrowing(
            *b.m_Unit->m_Source,
            [&]() -> SemaBailKind
            {
                bool queuedMarker = false;
                for (const auto& a : b.m_Interface->m_Types)
                {
                    const auto* bound =
                        a.m_Name == b.m_Name && b.m_Owner ? AssociatedTypeBound(program, *b.m_Owner, a) : nullptr;
                    if (!bound)
                    {
                        continue;
                    }
                    // D1014: a definition naming the template's params (`Wrap<T>`) is
                    // refused here when no instance can conform (the template has no
                    // conformance); a bare `T` or a conditional / arg-carrying conformance
                    // is checked per instance (instances.cpp, associated_bound_miss).
                    const bool k_Generic = TypeMentionsParameter(b.m_Type);
                    // RF2.d.7 (F-049): marker bounds wait for final traits (the traits
                    // phase runs after signatures: a destructor clears Copy there).
                    if (!k_Generic &&
                        (bound->m_CopyBound || bound->m_PlainBound || bound->m_ShareBound || bound->m_TransferBound))
                    {
                        m_Markers.emplace_back(b, bound);
                        queuedMarker = true;
                    }
                    if (k_Generic && (b.m_Type.m_Form != Type::Form::Named || !b.m_Type.m_Traits ||
                                      !b.m_Type.m_Traits->m_Parametric))
                    {
                        continue;
                    }
                    for (size_t j = 0; j < bound->m_Interfaces.size(); ++j)
                    {
                        const auto* interface = bound->m_Interfaces[j].second;
                        const auto& written = bound->m_InterfaceArgs[j];
                        if (k_Generic &&
                            (!interface || !interface->m_Generics.empty() ||
                             program.m_Conformances.contains({interface, b.m_Type.m_Name}) ||
                             program.m_Conformances.contains({interface, ConformanceKey(program, b.m_Type)})))
                        {
                            continue;
                        }
                        if (k_Generic || !SatisfiesBound(program, b.m_Type, interface, written))
                        {
                            return FailNonThrowing(
                                *b.m_Unit->m_Source, "E0414",
                                "associated type '" + b.m_Name + "' of " + b.m_Interface->m_Name + " is `" +
                                    DisplayDiagnosticType(program, b.m_Type) + "`, which does not implement " +
                                    BoundDisplay(program, interface, written) + " (its bound in the interface)",
                                b.m_Span);
                        }
                    }
                }
                if (!queuedMarker)
                {
                    m_Markers.emplace_back(b, nullptr);
                }
                return SemaBailKind::None;
            });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            bail = k_Outcome.m_Bail;
            break;
        }
    }
    m_Bounds.clear();
    return bail;
}
void AssociatedChecks::CheckMarkers(const Program& program)
{
    SemaBailKind bail = SemaBailKind::None;
    for (const auto& [k_B, k_Bound] : m_Markers)
    {
        const auto k_Outcome = RecoverNonThrowing(
            *k_B.m_Unit->m_Source,
            [&]() -> SemaBailKind
            {
                std::optional<std::unordered_set<std::string_view>> seen;
                // Compiler lang-item interfaces (`Index`, `IndexMut`, `Deref`, `DerefMut`,
                // `Operation`) legitimately bind a container/future's parametric `<linear T>`
                // to `Output`/`Target` (e.g. `ArrayList<linear T>`, `Job<linear R>`).
                const bool k_LinearParamLangInterface =
                    k_B.m_Interface && (program.IsLangItem(LangItem::Index, k_B.m_Interface) ||
                                        program.IsLangItem(LangItem::IndexMut, k_B.m_Interface) ||
                                        program.IsLangItem(LangItem::Deref, k_B.m_Interface) ||
                                        program.IsLangItem(LangItem::DerefMut, k_B.m_Interface) ||
                                        program.IsLangItem(LangItem::Operation, k_B.m_Interface));
                if (!(k_LinearParamLangInterface && TypeMentionsParameter(k_B.m_Type)) &&
                    AssociatedTypeHoldsLinear(program, k_B.m_Type, seen))
                {
                    return FailNonThrowing(*k_B.m_Unit->m_Source, "E0126",
                                           "associated type '" + k_B.m_Name + "' of " + k_B.m_Interface->m_Name +
                                               " cannot be linear type '" + DisplayDiagnosticType(program, k_B.m_Type) +
                                               "'; use a '<linear V>' type parameter on the interface instead",
                                           k_B.m_Span);
                }
                if (k_Bound)
                {
                    if (const char* marker = AssociatedMarkerMiss(program, *k_Bound, k_B.m_Type))
                    {
                        return FailNonThrowing(*k_B.m_Unit->m_Source, "E0414",
                                               "associated type '" + k_B.m_Name + "' of " + k_B.m_Interface->m_Name +
                                                   " is `" + DisplayDiagnosticType(program, k_B.m_Type) +
                                                   "`, which is not " + marker + " (its bound in the interface)" +
                                                   BoundFailureTail(program, marker, k_B.m_Type),
                                               k_B.m_Span);
                    }
                }
                return SemaBailKind::None;
            });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            bail = k_Outcome.m_Bail;
            break;
        }
    }
    m_Markers.clear();
    if (bail != SemaBailKind::None)
    {
        SetThreadBail(bail);
    }
}

} // namespace Agni
