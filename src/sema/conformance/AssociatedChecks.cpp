#include "sema/conformance/AssociatedChecks.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto AssociatedChecks::CheckBounds(Program& program) -> SemaBailKind
{
    SemaBailKind bail = SemaBailKind::None;
    for (const auto& b : m_Bounds)
    {
        const auto k_Outcome = RecoverNonThrowing(
            *b.m_Unit->m_Source,
            [&]() -> SemaBailKind
            {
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
                if (const char* marker = AssociatedMarkerMiss(program, *k_Bound, k_B.m_Type))
                {
                    return FailNonThrowing(*k_B.m_Unit->m_Source, "E0414",
                                           "associated type '" + k_B.m_Name + "' of " + k_B.m_Interface->m_Name +
                                               " is `" + DisplayDiagnosticType(program, k_B.m_Type) +
                                               "`, which is not " + marker + " (its bound in the interface)" +
                                               BoundFailureTail(program, marker, k_B.m_Type),
                                           k_B.m_Span);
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
