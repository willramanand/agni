#include "sema/passes/layouts.h"

#include <cstddef>
#include <memory>
#include <set>
#include <string>

#include "base/string_hash.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/program.h"
#include "model/storage_layout.h"
#include "model/unit.h"
#include "sema/gpu_layout.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/units.h"
#include "sema/types/nominal_layout.h"
#include "source/source_file.h"

namespace crux {

void CheckLayouts(Program& program, const PhaseUnits& phase_units,
                  DeclarationRecovery& recovery, WorkerLayouts* worker) {
  std::set<std::string> active;

  program.checking_phase = Program::phase_other;
  if ((!phase_units.RootOnly() && !phase_units.HasHydrated()) ||
      !program.nominal_layouts || !program.nominal_depths) {
    program.nominal_layouts =
        std::make_unique<StringUnorderedMap<StorageLayout>>();
    program.nominal_depths = std::make_unique<StringUnorderedMap<size_t>>();
    if (program.structures && program.enumerations) {
      const size_t total =
          program.structures->size() + program.enumerations->size();
      program.nominal_layouts->reserve(total);
      program.nominal_depths->reserve(total);
    }
  }
  const auto measure = [&](Source& source, auto& declaration) {
    if (!declaration.generics.empty()) {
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
      MeasureLayout(program, worker, active, declaration.type, source,
                    declaration.span);
      guard.failed = false;
    });
  };
  for (size_t index : phase_units.DependencyOrder()) {
    const ScopedUnitVisit visiting(program, program.units[index].get());
    auto& unit = *program.units[index];
    for (auto& structure : unit.module.structures) {
      measure(*unit.source, structure);
    }
    for (auto& enumeration : unit.module.enumerations) {
      measure(*unit.source, enumeration);
    }
  }
  // H3.4a: `@layout::gpu` checks the measured layout (E0841,
  // src/ir/record_layout.cc gpu_check).
  for (size_t index : phase_units.DependencyOrder()) {
    const ScopedUnitVisit visiting(program, program.units[index].get());
    auto& unit = *program.units[index];
    for (auto& structure : unit.module.structures) {
      if (structure.c_layout && !structure.poisoned) {
        recovery.Check(*unit.source, structure, [&] {
          layout::GpuCheck(program, *unit.source, structure);
        });
      }
    }
  }
  // R4c c5: instances the signatures made (fields resolved, traits settle
  // next).
  const auto instance = [&](const auto& made) {
    if (phase_units.HasHydrated() &&
        program.nominal_layouts->contains(made->type.name.str())) {
      return;
    }
    auto& source = *(made->instance_of ? made->instance_of->generic_unit
                                       : made->generic_unit)
                        ->source;
    const auto outcome = RecoverNonThrowing(source, [&] {
      active.clear();
      MeasureLayout(program, worker, active, made->type, source, made->span);
    });
    if (outcome.bail != SemaBailKind::kNone) {
      recovery.Stop(outcome.bail);
    }
  };
  for (const auto& made : program.structure_instances) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
  for (const auto& made : program.enumeration_instances) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
  for (const auto& made : program.tuple_structures) {
    if (recovery.stopped()) {
      return;
    }
    instance(made);
  }
}
void CheckResultLayouts(Program& program, Unit& unit, WorkerLayouts* worker) {
  std::set<std::string> active;
  for (const auto& shape : program.result_shapes) {
    const auto outcome = RecoverNonThrowing(*unit.source, [&] {
      active.clear();
      if (shape->module_name == unit.module.name) {
        MeasureLayout(program, worker, active, shape->type, *unit.source,
                      shape->span);
      }
    });
    if (outcome.bail != SemaBailKind::kNone) {
#if defined(__cpp_exceptions)
      // Wave R6e: remove once BodyScheduling.cpp checks SemaBailKind
      throw Stop{};
#endif
      return;
    }
  }
}

}  // namespace crux
