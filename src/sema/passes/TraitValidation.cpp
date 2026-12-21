#include "sema/passes/TraitValidation.hpp"

#include <cstddef>
#include <memory>
#include <utility>

#include "CapabilityGraph.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/TypeFacts.hpp"
#include "model/Unit.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/passes/CapabilityPromises.hpp"
#include "sema/passes/MarkerOverrides.hpp"
#include "sema/passes/PackedFields.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/ArrayStorage.hpp"

namespace Agni
{

namespace
{

void CheckInstanceArrays(Program& program, DeclarationRecovery& recovery)
{
    const auto k_Check = [&](const auto& instance)
    {
        if (instance->m_Type.m_Traits->m_Parametric ||
            !program.m_NominalLayouts->contains(instance->m_Type.m_Name.Str()))
        {
            return;
        }
        auto& source =
            *(instance->m_InstanceOf ? instance->m_InstanceOf->m_GenericUnit : instance->m_GenericUnit)->m_Source;
        const auto k_Fields = [&](const auto& list)
        {
            for (const auto& field : list)
            {
                CheckFieldArrays(program, source, field.m_Type, field.m_Span);
            }
        };
        recovery.Check(source, *instance,
                       [&]
                       {
                           if constexpr (requires { instance->m_Fields; })
                           {
                               k_Fields(instance->m_Fields);
                           }
                           else
                           {
                               for (const auto& variant : instance->m_Variants)
                               {
                                   k_Fields(variant.m_Fields);
                               }
                           }
                       });
    };
    for (const auto& instance : program.m_StructureInstances)
    {
        k_Check(instance);
    }
    for (const auto& instance : program.m_EnumerationInstances)
    {
        k_Check(instance);
    }
    for (const auto& tuple : program.m_TupleStructures)
    {
        k_Check(tuple);
    }
}

} // namespace

// Nominal traits are shared by every resolved use, including forward signatures.
void CheckTraits(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                 bool previewCapabilityPromises, const std::function<DistinctTypeRangeChecks(size_t)>& rangeChecks)
{
    program.m_StrictCapabilityPromises = k_StrictCapabilityPromises;
    CapabilityGraph graph;
    graph.SetStrictPromises(program.m_StrictCapabilityPromises);
    if (!program.m_CapFormulas)
    {
        program.m_CapFormulas = std::make_shared<CapFormulaGraph>();
    }
    graph.SetFormulaGraph(program.m_CapFormulas);
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const auto& unit = program.m_Units[k_Index];
        const ScopedUnitVisit k_Visiting(program, unit.get());
        for (auto& structure : unit->m_Module.m_Structures)
        {
            if (!structure.m_Poisoned && !structure.m_SnapshotHydrated)
            {
                graph.Add(structure, program.IsLangItem(LangItem::InteriorMut, &structure),
                          StructureHasNoPadding(program, structure));
            }
        }
        for (auto& enumeration : unit->m_Module.m_Enumerations)
        {
            if (!enumeration.m_Poisoned && !enumeration.m_SnapshotHydrated)
            {
                graph.Add(enumeration);
            }
        }
    }
    for (const auto& instance : program.m_StructureInstances)
    {
        if (!instance->m_Poisoned && !instance->m_SnapshotHydrated)
        {
            graph.Add(*instance, false, StructureHasNoPadding(program, *instance));
        }
    }
    for (const auto& instance : program.m_EnumerationInstances)
    {
        if (!instance->m_Poisoned && !instance->m_SnapshotHydrated)
        {
            graph.Add(*instance);
        }
    }
    for (const auto& tuple : program.m_TupleStructures)
    {
        if (!tuple->m_Poisoned && !tuple->m_SnapshotHydrated)
        {
            graph.Add(*tuple, false, StructureHasNoPadding(program, *tuple));
        }
    }
    for (const auto& closure : program.m_ClosureEnvironments)
    {
        if (!closure->m_Poisoned && !closure->m_SnapshotHydrated)
        {
            graph.Add(*closure, false, StructureHasNoPadding(program, *closure));
        }
    }
    static_cast<void>(graph.Settle());
    program.m_TraitsFinal = true;
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const auto& unit = program.m_Units[k_Index];
        CheckRedundantMarkerOverrides(*unit, recovery);
        if (recovery.Stopped())
        {
            return;
        }
        if (const auto k_Bail = CheckCapabilityPromises(program, *unit); k_Bail != SemaBailKind::None)
        {
            recovery.Stop(k_Bail);
            return;
        }
    }
    if (previewCapabilityPromises)
    {
        PreviewCapabilityPromises(program);
    }
    if (program.m_TypeFacts)
    {
        program.m_TypeFacts->clear();
    }
    const auto k_Bounds = std::move(program.m_DeferredBounds);
    program.m_DeferredBounds.clear();
    program.m_DeferredCopy.clear();
    for (const auto& check : k_Bounds)
    {
        const auto k_Outcome = RecoverNonThrowing(*check.m_Unit->m_Source,
                                                  [&]
                                                  {
                                                      RecheckBounds(program, check);
                                                  });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            recovery.Stop(k_Outcome.m_Bail);
            return;
        }
    }
    CheckInstanceArrays(program, recovery);
    for (const size_t k_Index : units.DeclarationOrder())
    {
        CheckPackedFields(*program.m_Units[k_Index], recovery);
    }
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const DistinctTypeRangeChecks k_Checks = rangeChecks ? rangeChecks(k_Index) : DistinctTypeRangeChecks{};
        CheckDistinctTypesAndEnums(*program.m_Units[k_Index], recovery, k_Checks);
    }
}

} // namespace Agni
