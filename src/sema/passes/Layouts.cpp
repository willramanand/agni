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

namespace Agni {

void CheckLayouts(Program& program, const PhaseUnits& phase_units,
                  DeclarationRecovery& recovery, WorkerLayouts* worker) {
  std::set<std::string> active;

  program.m_CheckingPhase = Program::k_PhaseOther;
  if ((!phase_units.RootOnly() && !phase_units.HasHydrated()) ||
      !program.m_NominalLayouts || !program.m_NominalDepths) {
    program.m_NominalLayouts =
        std::make_unique<StringUnorderedMap<StorageLayout>>();
    program.m_NominalDepths = std::make_unique<StringUnorderedMap<size_t>>();
    if (program.m_Structures && program.m_Enumerations) {
      const size_t total =
          program.m_Structures->size() + program.m_Enumerations->size();
      program.m_NominalLayouts->reserve(total);
      program.m_NominalDepths->reserve(total);
    }
  }
  const auto measure = [&](Source& source, auto& declaration) {
    if (!declaration.m_Generics.empty()) {
      return;  // a template has no layout; its instances do (measure_instances)
    }
    recovery.Check(source, declaration, [&] {
      active.clear();
      struct PoisonGuard {
        DeclarationRecovery& recovery;
        Program& program;
        std::set<std::string>& active;
        bool failed = true;
        ~PoisonGuard() {
          if (failed) {
            recovery.PoisonActive(program, active);
          }
        }
      } guard{recovery, program, active};
      MeasureLayout(program, worker, active, declaration.m_Type, source,
                    declaration.m_Span);
      guard.failed = false;
    });
  };
  for (size_t index : phase_units.DependencyOrder()) {
    const ScopedUnitVisit visiting(program, program.m_Units[index].get());
    auto& unit = *program.m_Units[index];
    for (auto& structure : unit.m_Module.m_Structures) {
      measure(*unit.m_Source, structure);
    }
    for (auto& enumeration : unit.m_Module.m_Enumerations) {
      measure(*unit.m_Source, enumeration);
    }
  }
  // H3.4a: `@layout::gpu` checks the measured layout (E0841,
  // src/ir/record_layout.cc gpu_check).
  for (size_t index : phase_units.DependencyOrder()) {
    const ScopedUnitVisit visiting(program, program.m_Units[index].get());
    auto& unit = *program.m_Units[index];
    for (auto& structure : unit.m_Module.m_Structures) {
      if (structure.m_CLayout && !structure.m_Poisoned) {
        recovery.Check(*unit.m_Source, structure, [&] {
          layout::GpuCheck(program, *unit.m_Source, structure);
        });
      }
    }
  }
  // R4c c5: instances the signatures made (fields resolved, traits settle
  // next).
  const auto instance = [&](const auto& made) {
    if (phase_units.HasHydrated() &&
        program.m_NominalLayouts->contains(made->m_Type.m_Name.Str())) {
      return;
    }
    auto& source = *(made->m_InstanceOf ? made->m_InstanceOf->m_GenericUnit
                                        : made->m_GenericUnit)
                        ->m_Source;
    const auto outcome = RecoverNonThrowing(source, [&] {
      active.clear();
      MeasureLayout(program, worker, active, made->m_Type, source, made->m_Span);
    });
    if (outcome.bail != SemaBailKind::None) {
      recovery.Stop(outcome.bail);
    }
  };
  for (const auto& made : program.m_StructureInstances) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
  for (const auto& made : program.m_EnumerationInstances) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
  for (const auto& made : program.m_TupleStructures) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
}
void CheckResultLayouts(Program& program, Unit& unit, WorkerLayouts* worker) {
  std::set<std::string> active;
  for (const auto& shape : program.m_ResultShapes) {
    const auto outcome = RecoverNonThrowing(*unit.m_Source, [&] {
      active.clear();
      if (shape->m_ModuleName == unit.m_Module.m_Name) {
        MeasureLayout(program, worker, active, shape->m_Type, *unit.m_Source,
                      shape->m_Span);
      }
    });
    if (outcome.bail != SemaBailKind::None) {
      SetThreadBail(outcome.bail);
      return;
    }
  }
}

}  // namespace Agni
