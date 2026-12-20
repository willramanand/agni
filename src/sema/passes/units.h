#ifndef AGNI_SRC_SEMA_PASSES_UNITS_H_
#define AGNI_SRC_SEMA_PASSES_UNITS_H_

#include <cstddef>
#include <span>
#include <vector>

#include "model/Arena.hpp"

namespace Agni {

struct Program;
struct Unit;

enum class CheckScope { kFull, kRootOnly, kDependencySnapshot };

// Unit membership and hydration are fixed before the first pass. Preserve
// source index order for declarations and dependency order for resolution.
// In a full check with no hydrated units, reuse the loader's dependency order.
class PhaseUnits {
 public:
  PhaseUnits(const Program& program, CheckScope scope);

  bool RootOnly() const { return scope_ == CheckScope::kRootOnly; }
  bool HasHydrated() const { return has_hydrated_; }
  // The package entry will be a dependency in the consuming program.
  bool RetainEntryChecks() const {
    return scope_ == CheckScope::kDependencySnapshot;
  }
  std::span<const size_t> DeclarationOrder() const { return declarations_; }
  const std::vector<size_t>& DependencyOrder() const;

 private:
  const Program& program_;
  CheckScope scope_;
  bool has_hydrated_ = false;
  std::vector<size_t> declarations_;
  std::vector<size_t> filtered_;
};

// Restore both the active unit and the allocation arena on all exits.
// A body-only recheck uses the unit's declarations but the edited body's arena.
class ScopedUnitVisit {
 public:
  ScopedUnitVisit(Program& program, Unit* unit);
  ScopedUnitVisit(Program& program, const Unit* unit, AstArena* arena);
  ~ScopedUnitVisit();

  ScopedUnitVisit(const ScopedUnitVisit&) = delete;
  ScopedUnitVisit& operator=(const ScopedUnitVisit&) = delete;

 private:
  Program& program_;
  const Unit* outer_;
  AstArenaScope arena_scope_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_PASSES_UNITS_H_
