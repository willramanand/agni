#include "sema/conformance/AssociatedChecks.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/generic_param.h"
#include "model/program.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/associated_types.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/bounds.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/parameters.h"
#include "sema/passes/declaration_recovery.h"
#include "source/source_file.h"

namespace crux
{

auto AssociatedChecks::CheckBounds(Program& program) -> SemaBailKind
{
    SemaBailKind bail = SemaBailKind::kNone;
    for (const auto& b : m_Bounds)
    {
        const auto outcome = RecoverNonThrowing(
            *b.m_Unit->source,
            [&]() -> SemaBailKind
            {
                for (const auto& a : b.m_Interface->types)
                {
                    const auto* bound =
                        a.name == b.m_Name && b.m_Owner ? AssociatedTypeBound(program, *b.m_Owner, a) : nullptr;
                    if (!bound)
                    {
                        continue;
                    }
                    // D1014: a definition naming the template's params (`Wrap<T>`) is
                    // refused here when no instance can conform (the template has no
                    // conformance); a bare `T` or a conditional / arg-carrying conformance
                    // is checked per instance (instances.cpp, associated_bound_miss).
                    const bool generic = TypeMentionsParameter(b.m_Type);
                    // RF2.d.7 (F-049): marker bounds wait for final traits (the traits
                    // phase runs after signatures: a destructor clears Copy there).
                    if (!generic &&
                        (bound->copy_bound || bound->plain_bound || bound->share_bound || bound->transfer_bound))
                    {
                        m_Markers.push_back({b, bound});
                    }
                    if (generic && (b.m_Type.form != Type::Named || !b.m_Type.traits || !b.m_Type.traits->parametric))
                    {
                        continue;
                    }
                    for (size_t j = 0; j < bound->interfaces.size(); ++j)
                    {
                        const auto* interface = bound->interfaces[j].second;
                        const auto& written = bound->interface_args[j];
                        if (generic && (!interface || !interface->generics.empty() ||
                                        program.conformances.contains({interface, b.m_Type.name}) ||
                                        program.conformances.contains({interface, ConformanceKey(program, b.m_Type)})))
                        {
                            continue;
                        }
                        if (generic || !SatisfiesBound(program, b.m_Type, interface, written))
                        {
                            return FailNonThrowing(
                                *b.m_Unit->source, "E0414",
                                "associated type '" + b.m_Name + "' of " + b.m_Interface->name + " is `" +
                                    display_diagnostic_type(program, b.m_Type) + "`, which does not implement " +
                                    BoundDisplay(program, interface, written) + " (its bound in the interface)",
                                b.m_Span);
                        }
                    }
                }
                return SemaBailKind::kNone;
            });
        if (outcome.bail != SemaBailKind::kNone)
        {
            bail = outcome.bail;
            break;
        }
    }
    m_Bounds.clear();
    return bail;
}
void AssociatedChecks::CheckMarkers(const Program& program)
{
    SemaBailKind bail = SemaBailKind::kNone;
    for (const auto& [b, bound] : m_Markers)
    {
        const auto outcome = RecoverNonThrowing(
            *b.m_Unit->source,
            [&]() -> SemaBailKind
            {
                if (const char* marker = AssociatedMarkerMiss(program, *bound, b.m_Type))
                {
                    return FailNonThrowing(*b.m_Unit->source, "E0414",
                                           "associated type '" + b.m_Name + "' of " + b.m_Interface->name +
                                               " is `" + display_diagnostic_type(program, b.m_Type) +
                                               "`, which is not " + marker + " (its bound in the interface)" +
                                               BoundFailureTail(program, marker, b.m_Type),
                                           b.m_Span);
                }
                return SemaBailKind::kNone;
            });
        if (outcome.bail != SemaBailKind::kNone)
        {
            bail = outcome.bail;
            break;
        }
    }
    m_Markers.clear();
    if (bail != SemaBailKind::kNone)
    {
#if defined(__cpp_exceptions)
        // Wave R6e: remove once BodyScheduling.cpp checks SemaBailKind
        throw Stop{};
#endif
    }
}

} // namespace crux
