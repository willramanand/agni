#include "sema/passes/prepare.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "base/StringHash.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/units.h"
#include "source/SourceFile.hpp"

namespace Agni {

void PrepareCheck(Program& program, const PhaseUnits& units) {
  size_t source_bytes = 0;
  for (const auto& unit : program.units) {
    source_bytes += unit->source->m_Text.size();
  }
  constexpr size_t kPerByte = Program::type_name_bytes_per_source_byte;
  const size_t budget =
      source_bytes > SIZE_MAX / kPerByte ? SIZE_MAX : source_bytes * kPerByte;
  program.reclaim_failed = false;
  program.root_rechecking = units.RootOnly();
  if (units.RootOnly()) {
    // D243: the budgets follow the new program's size; the spend restarts from
    // the last full check's (the other units' names plus the old root's,
    // forget_root_checking gave back the root's result positions). The
    // interning table is reset, as a full check does: the composites built on
    // the old root's nominal types are keyed by names the new root replaces, so
    // a table kept across rechecks grows with every edit. Equality falls back
    // to the type text, so a Type built before the reset still compares equal
    // to one built after.
    reset_type_interning();
    program.type_name_budget =
        std::max(Program::minimum_type_name_budget, budget);
    program.alias_result_budget =
        std::max(Program::minimum_alias_result_budget, source_bytes);
    program.type_name_bytes_prior = program.type_name_bytes_full;
    program.type_name_bytes_start = interned_type_name_bytes();
    return;
  }
  // Allocate semantic lookup state after loading. Moving a Program remains
  // allocation-free.
  if (!units.HasHydrated() || !program.structures || !program.enumerations) {
    program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  }
  program.type_name_budget = std::max(program.type_name_budget, budget);
  // One compilation's types per thread: a long-lived thread (fuzzer, editor
  // service) must not keep every earlier compilation's interned types.
  reset_type_interning();
  program.type_name_bytes_start = interned_type_name_bytes();
  program.type_name_bytes_prior =
      units.HasHydrated() ? program.type_name_bytes_full : 0;
  program.alias_result_budget =
      std::max(program.alias_result_budget, source_bytes);
}

}  // namespace Agni
