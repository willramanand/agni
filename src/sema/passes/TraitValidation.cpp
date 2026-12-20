#include "sema/passes/TraitValidation.hpp"

#include <cstddef>
#include <memory>
#include <utility>

#include "capability_graph.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/TypeFacts.hpp"
#include "model/Unit.hpp"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/settle_instances.h"
#include "sema/passes/CapabilityPromises.hpp"
#include "sema/passes/MarkerOverrides.hpp"
#include "sema/passes/PackedFields.hpp"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/units.h"
#include "sema/types/array_storage.h"

namespace Agni
{

namespace
{

void CheckInstanceArrays(Program& program, DeclarationRecovery& recovery)
{
    const auto check = [&](const auto& instance)
    {
        if (instance->type.traits->parametric || !program.nominal_layouts->contains(instance->type.name.str()))
        {
            return;
        }
        auto& source = *(instance->instance_of ? instance->instance_of->generic_unit : instance->generic_unit)->source;
        const auto fields = [&](const auto& list)
        {
            for (const auto& field : list)
            {
                CheckFieldArrays(program, source, field.type, field.span);
            }
        };
        recovery.Check(source, *instance,
                       [&]
                       {
                           if constexpr (requires { instance->fields; })
                           {
                               fields(instance->fields);
                           }
                           else
                           {
                               for (const auto& variant : instance->variants)
                               {
                                   fields(variant.fields);
                               }
                           }
                       });
    };
    for (const auto& instance : program.structure_instances)
    {
        check(instance);
    }
    for (const auto& instance : program.enumeration_instances)
    {
        check(instance);
    }
    for (const auto& tuple : program.tuple_structures)
    {
        check(tuple);
    }
}

} // namespace

// Nominal traits are shared by every resolved use, including forward signatures.
void CheckTraits(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                 bool previewCapabilityPromises, const std::function<DistinctTypeRangeChecks(size_t)>& rangeChecks)
{
    program.strict_capability_promises = k_StrictCapabilityPromises;
    CapabilityGraph graph;
    graph.set_strict_promises(program.strict_capability_promises);
    if (!program.cap_formulas)
    {
        program.cap_formulas = std::make_shared<CapFormulaGraph>();
    }
    graph.set_formula_graph(program.cap_formulas);
    for (size_t index : units.DeclarationOrder())
    {
        auto& unit = program.units[index];
        const ScopedUnitVisit visiting(program, unit.get());
        for (auto& structure : unit->module.structures)
        {
            if (!structure.poisoned && !structure.snapshot_hydrated)
            {
                graph.add(structure, program.is_lang_item(LangItem::InteriorMut, &structure),
                          StructureHasNoPadding(program, structure));
            }
        }
        for (auto& enumeration : unit->module.enumerations)
        {
            if (!enumeration.poisoned && !enumeration.snapshot_hydrated)
            {
                graph.add(enumeration);
            }
        }
    }
    for (auto& instance : program.structure_instances)
    {
        if (!instance->poisoned && !instance->snapshot_hydrated)
        {
            graph.add(*instance, false, StructureHasNoPadding(program, *instance));
        }
    }
    for (auto& instance : program.enumeration_instances)
    {
        if (!instance->poisoned && !instance->snapshot_hydrated)
        {
            graph.add(*instance);
        }
    }
    for (auto& tuple : program.tuple_structures)
    {
        if (!tuple->poisoned && !tuple->snapshot_hydrated)
        {
            graph.add(*tuple, false, StructureHasNoPadding(program, *tuple));
        }
    }
    for (auto& closure : program.closure_environments)
    {
        if (!closure->poisoned && !closure->snapshot_hydrated)
        {
            graph.add(*closure, false, StructureHasNoPadding(program, *closure));
        }
    }
    graph.settle();
    program.traits_final = true;
    for (size_t index : units.DeclarationOrder())
    {
        auto& unit = program.units[index];
        CheckRedundantMarkerOverrides(*unit, recovery);
        if (recovery.stopped())
        {
            return;
        }
        if (const auto bail = CheckCapabilityPromises(program, *unit); bail != SemaBailKind::None)
        {
            recovery.Stop(bail);
            return;
        }
    }
    if (previewCapabilityPromises)
    {
        PreviewCapabilityPromises(program);
    }
    if (program.type_facts)
    {
        program.type_facts->clear();
    }
    const auto bounds = std::move(program.deferred_bounds);
    program.deferred_bounds.clear();
    program.deferred_copy.clear();
    for (const auto& check : bounds)
    {
        const auto outcome = RecoverNonThrowing(*check.unit->source, [&] { RecheckBounds(program, check); });
        if (outcome.bail != SemaBailKind::None)
        {
            recovery.Stop(outcome.bail);
            return;
        }
    }
    CheckInstanceArrays(program, recovery);
    for (size_t index : units.DeclarationOrder())
    {
        CheckPackedFields(*program.units[index], recovery);
    }
    for (size_t index : units.DeclarationOrder())
    {
        const DistinctTypeRangeChecks checks = rangeChecks ? rangeChecks(index) : DistinctTypeRangeChecks{};
        CheckDistinctTypesAndEnums(*program.units[index], recovery, checks);
    }
}

} // namespace Agni
