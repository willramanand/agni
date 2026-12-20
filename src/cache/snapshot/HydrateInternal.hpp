#ifndef AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_
#define AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

struct HydrateContext {
  Program& program;
  std::string_view pkg_id_filter;
  StringUnorderedMap<size_t>& live_by_mod;
  std::vector<std::function<void()>>& undo_steps;
  std::string abort_why;

  bool is_target_unit(size_t idx, const Unit& u) const {
    return !pkg_id_filter.empty()
               ? (!u.shipped_std && u.package_id == pkg_id_filter)
               : (u.shipped_std && idx > 0);
  }

  Unit* resolve_unit(const SnapUnitRef& ref) const {
    if (ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    return it == live_by_mod.end() ? nullptr : program.units[it->second].get();
  }

  std::pair<Unit*, const Interface*> resolve_iface(
      const SnapIfaceRef& ref) const {
    if (ref.module_name.empty()) {
      return {nullptr, nullptr};
    }
    const auto it = live_by_mod.find(ref.module_name);
    if (it == live_by_mod.end()) {
      return {nullptr, nullptr};
    }
    Unit* u = program.units[it->second].get();
    if (ref.iface_idx >= u->module.interfaces.size()) {
      return {nullptr, nullptr};
    }
    return {u, &u->module.interfaces[ref.iface_idx]};
  }

  Function* resolve_fn(const SnapFnRef& ref) const {
    if (ref.kind == 0 || ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    if (it == live_by_mod.end()) {
      return nullptr;
    }
    Unit* u = program.units[it->second].get();
    return ResolveUnitFn(*u, ref);
  }

  const Constant* resolve_const(const SnapConstRef& ref) const {
    if (ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    if (it == live_by_mod.end()) {
      return nullptr;
    }
    const Unit& u = *program.units[it->second];
    return ref.const_idx < u.module.constants.size()
               ? &u.module.constants[ref.const_idx]
               : nullptr;
  }

  template <typename Map, typename Key, typename Value>
  void save_map_write(Map& mp, const Key& key, Value new_val) {
    const auto it = mp.find(key);
    if (it == mp.end()) {
      undo_steps.emplace_back([&mp, k = key]() { mp.erase(k); });
      mp.emplace(key, std::move(new_val));
    } else {
      auto prev = it->second;
      undo_steps.emplace_back([&mp, k = key, prev = std::move(prev)]() mutable {
        mp[k] = std::move(prev);
      });
      it->second = std::move(new_val);
    }
  }
};

bool ApplyUnitFixups(HydrateContext& ctx, StdSnapshotHydration& hydration);
bool HydrateNominalTables(HydrateContext& ctx,
                          const StdSnapshotHydration& hydration,
                          const ProgramTablesBlob& pt);
bool HydrateConformanceAndChecks(HydrateContext& ctx,
                                 const ProgramTablesBlob& pt);
bool CheckHydrationCompleteness(HydrateContext& ctx);

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_
