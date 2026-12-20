#include "sema/passes/Units.hpp"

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
  declarations_.reserve(program.m_Units.size());
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (program.m_Units[i]->m_SnapshotHydrated) {
      has_hydrated_ = true;
    } else {
      declarations_.push_back(i);
    }
  }
  if (has_hydrated_) {
    filtered_.reserve(program.m_Order.size());
    for (const size_t index : program.m_Order) {
      if (!program.m_Units[index]->m_SnapshotHydrated) {
        filtered_.push_back(index);
      }
    }
  }
}

const std::vector<size_t>& PhaseUnits::DependencyOrder() const {
  if (RootOnly()) {
    return declarations_;
  }
  return has_hydrated_ ? filtered_ : program_.m_Order;
}

ScopedUnitVisit::ScopedUnitVisit(Program& program, Unit* unit)
    : ScopedUnitVisit(program, unit,
                      unit ? EnsureArena(unit->m_Module).get() : nullptr) {}

ScopedUnitVisit::ScopedUnitVisit(Program& program, const Unit* unit,
                                 AstArena* arena)
    : program_(program), outer_(program.m_CheckingUnit), arena_scope_(arena) {
  program_.m_CheckingUnit = unit;
}

ScopedUnitVisit::~ScopedUnitVisit() { program_.m_CheckingUnit = outer_; }

}  // namespace Agni
