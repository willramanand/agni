#include "sema/passes/TemplateSignatures.hpp"

#include <cstddef>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/ResolveAlias.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void ResolveTemplateBounds(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    // D478: every template's bounds resolve before any field / signature makes an
    // instance.
    for (size_t index : units.DeclarationOrder())
    {
        const ScopedUnitVisit visiting(program, program.m_Units[index].get());
        auto& unit = program.m_Units[index];
        for (auto& structure : unit->m_Module.m_Structures)
        {
            if (!structure.m_Generics.empty())
            {
                recovery.Check(*unit->m_Source, structure,
                               [&]
                               {
                                   if (structure.m_RefStruct)
                                   {
                                       const TypeParameters scope(program, structure.m_Generics);
                                       ResolveBounds(program, *unit, structure.m_Generics, BoundSite::kRefStruct);
                                   }
                                   else
                                   {
                                       ResolveBounds(program, *unit, structure.m_Generics, BoundSite::kType);
                                   }
                               });
            }
        }
        for (auto& enumeration : unit->m_Module.m_Enumerations)
        {
            if (!enumeration.m_Generics.empty())
            {
                recovery.Check(*unit->m_Source, enumeration,
                               [&]
                               {
                                   ResolveBounds(program, *unit, enumeration.m_Generics, BoundSite::kType);
                               });
            }
        }
        // RF2.d.6 (F-035): `type PassFn<B: Backend> = &Fn(&mut Pass<B>);` — the
        // target's instances see B's bounds, and each use checks its arguments
        // (instantiate_type).
        for (auto& alias : unit->m_Module.m_Aliases)
        {
            if (!alias.m_Generics.empty())
            {
                recovery.Check(*unit->m_Source, alias,
                               [&]
                               {
                                   ResolveBounds(program, *unit, alias.m_Generics, BoundSite::kType);
                               });
            }
        }
    }
}
// Unused aliases still report cycles and bounds; importers find them resolved.
// A failure poisons the alias (ResolveAlias). RF2.d.7 (F-048): run once every
// struct / enum / alias template's bounds resolve (Phases::signatures), so a
// target instantiating `Pass<B>` whose field is `B.Item` sees B's bounds.
auto ResolveModuleAliases(Program& program, Unit& unit) -> SemaBailKind
{
    for (auto& alias : unit.m_Module.m_Aliases)
    {
        if (!alias.m_Poisoned)
        {
            const auto outcome = RecoverNonThrowing(*unit.m_Source,
                                                    [&]
                                                    {
                                                        ResolveAlias(program, unit, alias);
                                                    });
            if (outcome.bail != SemaBailKind::None)
            {
                return outcome.bail;
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
