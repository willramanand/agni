#include "sema/generics/SettleInstances.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "capability_graph.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/record_layout.h"
#include "ir/type_storage.h"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/NominalLayout.hpp"
#include "source/Span.hpp"

namespace Agni {

bool StructureHasNoPadding(const Program& program, const Structure& s) {
  if (s.m_Type.m_Traits &&
      (s.m_Type.m_Traits->m_Parametric || s.m_Type.m_Traits->m_NeverDrops)) {
    return false;
  }
  if (s.HasDestructor() || s.m_CUnion || s.m_COpaque || s.m_Closure ||
      s.m_AsyncFn ||
      (s.m_InstanceOf && (s.m_InstanceOf->m_Closure || s.m_InstanceOf->m_AsyncFn)) ||
      s.m_Poisoned || !program.m_NominalLayouts) {
    return false;
  }
  const auto lookup_nominal_layout =
      [&](const std::string& name) -> const StorageLayout* {
    if (auto* ctx = active_body_ctx) {
      if (auto it = ctx->layout_cache.layouts.find(name);
          it != ctx->layout_cache.layouts.end()) {
        return &it->second;
      }
    }
    const auto it = program.m_NominalLayouts->find(name);
    return it != program.m_NominalLayouts->end() ? &it->second : nullptr;
  };
  const auto* whole = lookup_nominal_layout(s.m_Type.m_Name.Str());
  if (!whole) {
    return false;
  }
  const uint64_t size = whole->m_Size;
  auto nominal_size = [&](const Type& named) -> StorageLayout {
    if (named.m_Name == "void" && named.m_Form == Type::Form::Named) {
      return StorageLayout{0, 1};
    }
    const auto* it = lookup_nominal_layout(named.m_Name.Str());
    return it ? *it : StorageLayout{0, 1};
  };
  if (layout::HasBitfields(s)) {
    uint64_t bits = 0;
    for (const auto& field : s.m_Fields) {
      const auto width = layout::BitWidth(field);
      if (width != 0) {
        bits += width;
      } else {
        bits += layout::LayoutWith(field.m_Type, nominal_size).m_Size * 8;
      }
    }
    return bits == size * 8;
  }
  uint64_t packed = 0;
  for (const auto& field : s.m_Fields) {
    packed += layout::LayoutWith(field.m_Type, nominal_size).m_Size;
  }
  return size == packed;
}

// Poisons the queued instances without laying them out (their group failed to
// resolve).
void DiscardPendingInstances(Program& program) {
  for (const auto& name : ActiveUnsettledInstances(program)) {
    if (auto found = program.m_Structures->find(name);
        found != program.m_Structures->end()) {
      found->second->m_Poisoned = true;
    } else if (auto e = program.m_Enumerations->find(name);
               e != program.m_Enumerations->end()) {
      e->second->m_Poisoned = true;
    }
  }
  ActiveUnsettledInstances(program).clear();
  ActiveDeferredStorage(program).clear();
  if (program.m_TraitsFinal) {
    ActiveDeferredCopy(program).clear();
    ActiveDeferredBounds(program).clear();
  }
}

// R4c c5: the instances made in a body (traits_final) get their layout once the
// outermost one has every field resolved, through the same MeasureLayout the
// layouts pass uses (a by-value cycle is E0102, the size and depth limits
// E0002), then the storage checks of the field types resolved meanwhile run. A
// failure poisons the whole group (D201) and rethrows.
void SettlePendingInstances(Program& program) {
  const auto names = std::move(ActiveUnsettledInstances(program));
  const auto checks = std::move(ActiveDeferredStorage(program));
  const auto bounds = std::move(ActiveDeferredBounds(program));
  bool revisit = names.size() > 1;
  ActiveUnsettledInstances(program).clear();
  ActiveDeferredStorage(program).clear();
  ActiveDeferredCopy(program).clear();
  ActiveDeferredBounds(program).clear();
  struct SettleGuard {
    Program& program;
    const std::vector<std::string>& names;
    bool active = true;
    ~SettleGuard() {
      if (!active) {
        return;
      }
      program.m_UnsettledInstances = names;
      DiscardPendingInstances(program);
    }
  } guard{program, names};
  std::set<std::string> active;
  CapabilityGraph graph;
  graph.set_strict_promises(program.m_StrictCapabilityPromises);
  std::vector<Structure*> pending_structs;
  for (const auto& name : names) {
    const Type* type = nullptr;
    const Unit* owner = nullptr;
    Span span;
    if (auto found = program.m_Structures->find(name);
        found != program.m_Structures->end()) {
      type = &found->second->m_Type;
      owner = found->second->m_Tuple ? found->second->m_GenericUnit
                                   : found->second->m_InstanceOf->m_GenericUnit;
      span = found->second->m_Span;
      // A legal self edge crosses indirection, so it cannot
      // affect Copy or cleanup. The presence bits feed only
      // themselves, except a struct destructor can release a
      // linear duty through an optional owner of Self.
      revisit = revisit || (type->m_Traits->m_Destructor && type->m_Traits->m_Linear);
      pending_structs.push_back(found->second);
    } else {
      auto& made = *program.m_Enumerations->at(name);
      type = &made.m_Type;
      owner = made.m_InstanceOf->m_GenericUnit;
      span = made.m_Span;
      if (revisit) {
        graph.add(made);
      }
    }
    active.clear();
    MeasureLayout(program, ActiveWorkerLayouts(), active, *type, *owner->m_Source,
                  span);
    if (HasThreadBail()) {
      return;
    }
  }
  if (revisit) {
    for (Structure* s : pending_structs) {
      graph.add(*s, false, StructureHasNoPadding(program, *s));
    }
    graph.settle();
  } else {
    for (Structure* s : pending_structs) {
      const bool no_pad = StructureHasNoPadding(program, *s);
      if (s->m_Tuple) {
        settle_fields(*s, no_pad, program.m_StrictCapabilityPromises);
      } else if (s->m_InstanceOf) {
        settle_instance_traits(*s, no_pad, program.m_StrictCapabilityPromises);
      }
    }
  }
  for (const auto& check : bounds) {
    RecheckBounds(program, check);
    if (HasThreadBail()) {
      return;
    }
  }
  for (const auto& check : checks) {
    const UninitLinearArrayScope uninit_scope(check.m_AllowUninit);
    ValidateArrayStorage(program, *check.m_Unit->m_Source, check.m_Type, check.m_Span);
    if (HasThreadBail()) {
      return;
    }
  }
  guard.active = false;
}

}  // namespace Agni
