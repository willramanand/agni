#include "sema/passes/Layouts.hpp"

#include <cstddef>
#include <memory>
#include <set>
#include <string>

#include "base/StringHash.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "sema/GpuLayout.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/NominalLayout.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckLayouts(Program& program, const PhaseUnits& phaseUnits, DeclarationRecovery& recovery, WorkerLayouts* worker)
{
    std::set<std::string> active;

    program.m_CheckingPhase = Program::k_PhaseOther;
    if ((!phaseUnits.RootOnly() && !phaseUnits.HasHydrated()) || !program.m_NominalLayouts || !program.m_NominalDepths)
    {
        program.m_NominalLayouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
        program.m_NominalDepths = std::make_unique<StringUnorderedMap<size_t>>();
        if (program.m_Structures && program.m_Enumerations)
        {
            const size_t k_Total = program.m_Structures->size() + program.m_Enumerations->size();
            program.m_NominalLayouts->reserve(k_Total);
            program.m_NominalDepths->reserve(k_Total);
        }
    }
    const auto k_Measure = [&](Source& source, auto& declaration)
    {
        if (!declaration.m_Generics.empty())
        {
            return; // a template has no layout; its instances do (measure_instances)
        }
        recovery.Check(source, declaration,
                       [&]
                       {
                           active.clear();
                           struct PoisonGuard
                           {
                               DeclarationRecovery& m_Recovery;
                               Program& m_Program;
                               std::set<std::string>& m_Active;
                               bool m_Failed = true;
                               ~PoisonGuard()
                               {
                                   if (m_Failed)
                                   {
                                       m_Recovery.PoisonActive(m_Program, m_Active);
                                   }
                               }
                           } guard{recovery, program, active};
                           MeasureLayout(program, worker, active, declaration.m_Type, source, declaration.m_Span);
                           guard.m_Failed = false;
                       });
    };
    for (const size_t k_Index : phaseUnits.DependencyOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = *program.m_Units[k_Index];
        for (auto& structure : unit.m_Module.m_Structures)
        {
            k_Measure(*unit.m_Source, structure);
        }
        for (auto& enumeration : unit.m_Module.m_Enumerations)
        {
            k_Measure(*unit.m_Source, enumeration);
        }
    }
    // H3.4a: `@Layout::gpu` checks the measured layout (E0841,
    // src/ir/record_layout.cc gpu_check).
    for (const size_t k_Index : phaseUnits.DependencyOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = *program.m_Units[k_Index];
        for (auto& structure : unit.m_Module.m_Structures)
        {
            if (structure.m_CLayout && !structure.m_Poisoned)
            {
                recovery.Check(*unit.m_Source, structure,
                               [&]
                               {
                                   Layout::GpuCheck(program, *unit.m_Source, structure);
                               });
            }
        }
    }
    // R4c c5: instances the signatures made (fields resolved, traits settle
    // next).
    const auto k_Instance = [&](const auto& made)
    {
        if (phaseUnits.HasHydrated() && program.m_NominalLayouts->contains(made->m_Type.m_Name.Str()))
        {
            return;
        }
        auto& source = *(made->m_InstanceOf ? made->m_InstanceOf->m_GenericUnit : made->m_GenericUnit)->m_Source;
        const auto k_Outcome =
            RecoverNonThrowing(source,
                               [&]
                               {
                                   active.clear();
                                   MeasureLayout(program, worker, active, made->m_Type, source, made->m_Span);
                               });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            recovery.Stop(k_Outcome.m_Bail);
        }
    };
    for (const auto& made : program.m_StructureInstances)
    {
        if (recovery.Stopped())
        {
            return;
        }
        k_Instance(made);
    }
    for (const auto& made : program.m_EnumerationInstances)
    {
        if (recovery.Stopped())
        {
            return;
        }
        k_Instance(made);
    }
    for (const auto& made : program.m_TupleStructures)
    {
        if (recovery.Stopped())
        {
            return;
        }
        k_Instance(made);
    }
}
void CheckResultLayouts(Program& program, Unit& unit, WorkerLayouts* worker)
{
    std::set<std::string> active;
    for (const auto& shape : program.m_ResultShapes)
    {
        const auto k_Outcome = RecoverNonThrowing(*unit.m_Source,
                                                  [&]
                                                  {
                                                      active.clear();
                                                      if (shape->m_ModuleName == unit.m_Module.m_Name)
                                                      {
                                                          MeasureLayout(program, worker, active, shape->m_Type,
                                                                        *unit.m_Source, shape->m_Span);
                                                      }
                                                  });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            SetThreadBail(k_Outcome.m_Bail);
            return;
        }
    }
}

} // namespace Agni
