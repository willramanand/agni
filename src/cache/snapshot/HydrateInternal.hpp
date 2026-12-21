#ifndef AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_
#define AGNI_SRC_CACHE_SNAPSHOT_HYDRATE_INTERNAL_H_

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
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
               ? (!u.m_ShippedStd && u.m_PackageId == pkg_id_filter)
               : (u.m_ShippedStd && idx > 0);
  }

  Unit* resolve_unit(const SnapUnitRef& ref) const {
    if (ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    return it == live_by_mod.end() ? nullptr : program.m_Units[it->second].get();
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
    Unit* u = program.m_Units[it->second].get();
    if (ref.iface_idx >= u->m_Module.m_Interfaces.size()) {
      return {nullptr, nullptr};
    }
    return {u, &u->m_Module.m_Interfaces[ref.iface_idx]};
  }

  Function* resolve_fn(const SnapFnRef& ref) const {
    if (ref.kind == 0 || ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    if (it == live_by_mod.end()) {
      return nullptr;
    }
    Unit* u = program.m_Units[it->second].get();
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
    const Unit& u = *program.m_Units[it->second];
    return ref.const_idx < u.m_Module.m_Constants.size()
               ? &u.m_Module.m_Constants[ref.const_idx]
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
