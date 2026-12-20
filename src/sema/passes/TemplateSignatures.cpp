#include "sema/passes/TemplateSignatures.hpp"

#include <cstddef>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/generics/bounds.h"
#include "sema/generics/type_parameters.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/units.h"
#include "sema/types/resolve_alias.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void ResolveTemplateBounds(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    // D478: every template's bounds resolve before any field / signature makes an
    // instance.
    for (size_t index : units.DeclarationOrder())
    {
        const ScopedUnitVisit visiting(program, program.units[index].get());
        auto& unit = program.units[index];
        for (auto& structure : unit->module.structures)
        {
            if (!structure.generics.empty())
            {
                recovery.Check(*unit->source, structure,
                               [&]
                               {
                                   if (structure.ref_struct)
                                   {
                                       const TypeParameters scope(program, structure.generics);
                                       ResolveBounds(program, *unit, structure.generics, BoundSite::kRefStruct);
                                   }
                                   else
                                   {
                                       ResolveBounds(program, *unit, structure.generics, BoundSite::kType);
                                   }
                               });
            }
        }
        for (auto& enumeration : unit->module.enumerations)
        {
            if (!enumeration.generics.empty())
            {
                recovery.Check(*unit->source, enumeration,
                               [&]
                               {
                                   ResolveBounds(program, *unit, enumeration.generics, BoundSite::kType);
                               });
            }
        }
        // RF2.d.6 (F-035): `type PassFn<B: Backend> = &Fn(&mut Pass<B>);` — the
        // target's instances see B's bounds, and each use checks its arguments
        // (instantiate_type).
        for (auto& alias : unit->module.aliases)
        {
            if (!alias.generics.empty())
            {
                recovery.Check(*unit->source, alias,
                               [&]
                               {
                                   ResolveBounds(program, *unit, alias.generics, BoundSite::kType);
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
    for (auto& alias : unit.module.aliases)
    {
        if (!alias.poisoned)
        {
            const auto outcome = RecoverNonThrowing(*unit.source,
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
