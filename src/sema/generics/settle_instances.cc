#include "sema/generics/settle_instances.h"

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
#include "sema/body/worker_context.h"
#include "sema/generics/instance_bounds.h"
#include "sema/types/array_storage.h"
#include "sema/types/nominal_layout.h"
#include "source/Span.hpp"

namespace Agni {

bool StructureHasNoPadding(const Program& program, const Structure& s) {
  if (s.type.traits &&
      (s.type.traits->parametric || s.type.traits->never_drops)) {
    return false;
  }
  if (s.has_destructor() || s.c_union || s.c_opaque || s.closure ||
      s.async_fn ||
      (s.instance_of && (s.instance_of->closure || s.instance_of->async_fn)) ||
      s.poisoned || !program.nominal_layouts) {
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
    const auto it = program.nominal_layouts->find(name);
    return it != program.nominal_layouts->end() ? &it->second : nullptr;
  };
  const auto* whole = lookup_nominal_layout(s.type.name.str());
  if (!whole) {
    return false;
  }
  const uint64_t size = whole->size;
  auto nominal_size = [&](const Type& named) -> StorageLayout {
    if (named.name == "void" && named.form == Type::Named) {
      return StorageLayout{0, 1};
    }
    const auto* it = lookup_nominal_layout(named.name.str());
    return it ? *it : StorageLayout{0, 1};
  };
  if (layout::HasBitfields(s)) {
    uint64_t bits = 0;
    for (const auto& field : s.fields) {
      const auto width = layout::BitWidth(field);
      if (width != 0) {
        bits += width;
      } else {
        bits += layout::LayoutWith(field.type, nominal_size).size * 8;
      }
    }
    return bits == size * 8;
  }
  uint64_t packed = 0;
  for (const auto& field : s.fields) {
    packed += layout::LayoutWith(field.type, nominal_size).size;
  }
  return size == packed;
}

// Poisons the queued instances without laying them out (their group failed to
// resolve).
void DiscardPendingInstances(Program& program) {
  for (const auto& name : ActiveUnsettledInstances(program)) {
    if (auto found = program.structures->find(name);
        found != program.structures->end()) {
      found->second->poisoned = true;
    } else if (auto e = program.enumerations->find(name);
               e != program.enumerations->end()) {
      e->second->poisoned = true;
    }
  }
  ActiveUnsettledInstances(program).clear();
  ActiveDeferredStorage(program).clear();
  if (program.traits_final) {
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
      program.unsettled_instances = names;
      DiscardPendingInstances(program);
    }
  } guard{program, names};
  std::set<std::string> active;
  CapabilityGraph graph;
  graph.set_strict_promises(program.strict_capability_promises);
  std::vector<Structure*> pending_structs;
  for (const auto& name : names) {
    const Type* type = nullptr;
    const Unit* owner = nullptr;
    Span span;
    if (auto found = program.structures->find(name);
        found != program.structures->end()) {
      type = &found->second->type;
      owner = found->second->tuple ? found->second->generic_unit
                                   : found->second->instance_of->generic_unit;
      span = found->second->span;
      // A legal self edge crosses indirection, so it cannot
      // affect Copy or cleanup. The presence bits feed only
      // themselves, except a struct destructor can release a
      // linear duty through an optional owner of Self.
      revisit = revisit || (type->traits->destructor && type->traits->linear);
      pending_structs.push_back(found->second);
    } else {
      auto& made = *program.enumerations->at(name);
      type = &made.type;
      owner = made.instance_of->generic_unit;
      span = made.span;
      if (revisit) {
        graph.add(made);
      }
    }
    active.clear();
    MeasureLayout(program, ActiveWorkerLayouts(), active, *type, *owner->source,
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
      if (s->tuple) {
        settle_fields(*s, no_pad, program.strict_capability_promises);
      } else if (s->instance_of) {
        settle_instance_traits(*s, no_pad, program.strict_capability_promises);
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
    const UninitLinearArrayScope uninit_scope(check.allow_uninit);
    ValidateArrayStorage(program, *check.unit->source, check.type, check.span);
    if (HasThreadBail()) {
      return;
    }
  }
  guard.active = false;
}

}  // namespace Agni
