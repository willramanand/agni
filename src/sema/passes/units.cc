#include "sema/passes/units.h"

#include <cstddef>
#include <vector>

#include "model/Arena.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

PhaseUnits::PhaseUnits(const Program& program, CheckScope scope)
    : program_(program), scope_(scope) {
  if (RootOnly()) {
    declarations_.push_back(0);
    return;
  }
  declarations_.reserve(program.units.size());
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (program.units[i]->snapshot_hydrated) {
      has_hydrated_ = true;
    } else {
      declarations_.push_back(i);
    }
  }
  if (has_hydrated_) {
    filtered_.reserve(program.order.size());
    for (const size_t index : program.order) {
      if (!program.units[index]->snapshot_hydrated) {
        filtered_.push_back(index);
      }
    }
  }
}

const std::vector<size_t>& PhaseUnits::DependencyOrder() const {
  if (RootOnly()) {
    return declarations_;
  }
  return has_hydrated_ ? filtered_ : program_.order;
}

ScopedUnitVisit::ScopedUnitVisit(Program& program, Unit* unit)
    : ScopedUnitVisit(program, unit,
                      unit ? ensure_arena(unit->module).get() : nullptr) {}

ScopedUnitVisit::ScopedUnitVisit(Program& program, const Unit* unit,
                                 AstArena* arena)
    : program_(program), outer_(program.checking_unit), arena_scope_(arena) {
  program_.checking_unit = unit;
}

ScopedUnitVisit::~ScopedUnitVisit() { program_.checking_unit = outer_; }

}  // namespace Agni
