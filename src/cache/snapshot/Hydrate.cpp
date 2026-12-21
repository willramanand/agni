#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache/snapshot/HydrateInternal.hpp"
#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace fs = std::filesystem;

using snapshot_internal::AllReqsLive;
using snapshot_internal::AstReader;
using snapshot_internal::BinReader;
using snapshot_internal::DecodeProgramTables;
using snapshot_internal::kMaxVecItems;
using snapshot_internal::ProgramTablesBlob;
using snapshot_internal::RawProgramEntry;
using snapshot_internal::ResolveUnitFn;
using snapshot_internal::ValidExportRelPath;

bool AttachStdAsyncPoll(Program& program,
                        StdSnapshotUnitFixups::AsyncFnFixup& fixup) {
  if (!fixup.fn || !fixup.poll || !fixup.fn->m_AsyncFunction ||
      fixup.fn->m_AsyncPoll) {
    return false;
  }
  fixup.poll->m_AsyncBody = fixup.fn;
  fixup.fn->m_AsyncPoll = fixup.poll.get();
  program.m_AsyncPolls.push_back(std::move(fixup.poll));
  return true;
}

namespace {

size_t HydrateSnapshotImpl(Program& program, const StdSnapshot& snapshot,
                           std::string_view pkg_id_filter,
                           bool strict_completeness) {
  auto hydration = std::move(program.m_SnapshotHydration);
  program.m_SnapshotHydration.reset();

  const bool pkg_mode = !pkg_id_filter.empty();
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return pkg_mode ? (!u.m_ShippedStd && u.m_PackageId == pkg_id_filter)
                    : (u.m_ShippedStd && idx > 0);
  };

  const bool saved_has_const_for = program.m_HasConstFor;
  const size_t saved_std_res_pos = program.m_StdResultPositions;
  const size_t saved_alias_res_pos = program.m_AliasResultPositions;
  const size_t saved_type_name_bytes = program.m_TypeNameBytesFull;
  const size_t saved_inst_name_bytes = program.m_InstanceNameBytes;
  const bool saved_had_structures = (program.m_Structures != nullptr);
  const bool saved_had_enums = (program.m_Enumerations != nullptr);
  const bool saved_had_layouts = (program.m_NominalLayouts != nullptr);
  const bool saved_had_depths = (program.m_NominalDepths != nullptr);
  const bool saved_had_body_checks = (program.m_NonRootBodyChecks != nullptr);
  const size_t saved_async_polls_size = program.m_AsyncPolls.size();
  const size_t saved_closure_envs_size = program.m_ClosureEnvironments.size();
  const size_t saved_struct_insts_size = program.m_StructureInstances.size();
  const size_t saved_enum_insts_size = program.m_EnumerationInstances.size();
  const size_t saved_tuples_size = program.m_TupleStructures.size();
  const size_t saved_results_size = program.m_ResultShapes.size();
  const size_t saved_cfor_size =
      program.m_NonRootBodyChecks
          ? program.m_NonRootBodyChecks->m_ConstForReqs.size()
          : 0;
  const size_t saved_gedge_size =
      program.m_NonRootBodyChecks
          ? program.m_NonRootBodyChecks->m_GenericEdges.size()
          : 0;
  const size_t saved_sassert_size =
      program.m_NonRootBodyChecks
          ? program.m_NonRootBodyChecks->m_StaticAssertReqs.size()
          : 0;
  std::vector<std::function<void()>> undo_steps;

  auto abort_all = [&](const char* why = nullptr) -> size_t {
    if (why) {
      if (const auto trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
          trace && *trace == "1") {
        std::fprintf(stderr, "[pkg-snap] abort_all: %s\n", why);
      }
    }
    for (auto it = undo_steps.rbegin(); it != undo_steps.rend(); ++it) {
      (*it)();
    }
    program.m_AsyncPolls.resize(saved_async_polls_size);
    program.m_ClosureEnvironments.resize(saved_closure_envs_size);
    program.m_StructureInstances.resize(saved_struct_insts_size);
    program.m_EnumerationInstances.resize(saved_enum_insts_size);
    program.m_TupleStructures.resize(saved_tuples_size);
    program.m_ResultShapes.resize(saved_results_size);
    if (!saved_had_body_checks) {
      program.m_NonRootBodyChecks.reset();
    } else if (program.m_NonRootBodyChecks) {
      program.m_NonRootBodyChecks->m_ConstForReqs.resize(saved_cfor_size);
      program.m_NonRootBodyChecks->m_GenericEdges.resize(saved_gedge_size);
      program.m_NonRootBodyChecks->m_StaticAssertReqs.resize(
          saved_sassert_size);
    }
    if (!saved_had_structures) {
      program.m_Structures.reset();
    }
    if (!saved_had_enums) {
      program.m_Enumerations.reset();
    }
    if (!saved_had_layouts) {
      program.m_NominalLayouts.reset();
    }
    if (!saved_had_depths) {
      program.m_NominalDepths.reset();
    }
    program.m_HasConstFor = saved_has_const_for;
    program.m_StdResultPositions = saved_std_res_pos;
    program.m_AliasResultPositions = saved_alias_res_pos;
    program.m_TypeNameBytesFull = saved_type_name_bytes;
    program.m_InstanceNameBytes = saved_inst_name_bytes;

    for (size_t i = 0; i < program.m_Units.size(); ++i) {
      auto& u = program.m_Units[i];
      if (!pkg_mode || is_target_unit(i, *u)) {
        u->m_SnapshotHydrated = false;
      }
    }
    program.m_HasSnapshotHydrated =
        std::any_of(program.m_Units.begin(), program.m_Units.end(),
                    [](const auto& u) { return u && u->m_SnapshotHydrated; });
    if (pkg_mode && program.m_HasSnapshotHydrated && hydration) {
      program.m_SnapshotHydration = std::move(hydration);
    }
    return 0;
  };

  if (!hydration || hydration->any_stale_on_disk ||
      hydration->unit_fixups.size() != program.m_Units.size()) {
    return abort_all();
  }

  // 1. Propagate transitive validity in dependency post-order
  // (`program.order`).
  //    All-or-nothing atomicity: if ANY unit that was decoded from the snapshot
  //    cannot be hydrated (missing fixup or unhydrated dependency), cancel
  //    hydration cleanly.
  for (const size_t idx : program.m_Order) {
    auto& u = *program.m_Units[idx];
    // Package and std snapshots share the loader's fixup table. Leave
    // other packages pending for their own pass in dependency order.
    if (!u.m_SnapshotHydrated || (pkg_mode && !is_target_unit(idx, u)) ||
        (!pkg_mode && idx > 0 && !u.m_ShippedStd && !u.m_PackageId.empty())) {
      continue;
    }
    if (!is_target_unit(idx, u) || !hydration->unit_fixups[idx]) {
      return abort_all();
    }
    for (const auto& [_, dep_idx] : u.m_Imports) {
      if (dep_idx >= program.m_Units.size()) {
        return abort_all();
      }
      const auto& dep = *program.m_Units[dep_idx];
      if (is_target_unit(dep_idx, dep) ? !dep.m_SnapshotHydrated : !pkg_mode) {
        return abort_all();
      }
    }
    for (const auto& [_, sym] : u.m_ImportedSymbols) {
      if (sym.m_Unit >= program.m_Units.size()) {
        return abort_all();
      }
      const auto& dep = *program.m_Units[sym.m_Unit];
      if (is_target_unit(sym.m_Unit, dep) ? !dep.m_SnapshotHydrated : !pkg_mode) {
        return abort_all();
      }
    }
  }

  // Build `live_by_mod` for hydrated target units (plus live upstream units in
  // package mode).
  StringUnorderedMap<size_t> live_by_mod;
  size_t hydrated_count = 0;
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    const auto& u = *program.m_Units[i];
    if (u.m_SnapshotHydrated && is_target_unit(i, u)) {
      if (u.m_Module.m_Name.empty() || !snapshot.FindModule(u.m_Module.m_Name)) {
        return abort_all();
      }
      live_by_mod.emplace(u.m_Module.m_Name, i);
      ++hydrated_count;
    }
  }
  if (hydrated_count == 0) {
    program.m_SnapshotHydration = std::move(hydration);
    return 0;
  }
  if (pkg_mode) {
    for (size_t i = 0; i < program.m_Units.size(); ++i) {
      const auto& u = *program.m_Units[i];
      if (!is_target_unit(i, u) && !u.m_Module.m_Name.empty()) {
        live_by_mod.try_emplace(u.m_Module.m_Name, i);
      }
    }
  }


  snapshot_internal::HydrateContext ctx{
      program, pkg_id_filter, live_by_mod, undo_steps, {}};
  if (!snapshot_internal::ApplyUnitFixups(ctx, *hydration)) {
    return abort_all();
  }

  // 3. Decode & hydrate Program-level tables filtered strictly to
  // `live_by_mod`.
  ProgramTablesBlob pt_storage;
  const ProgramTablesBlob* pt_ptr = nullptr;
  if (snapshot.raw_bytes.empty() && snapshot.decoded_prog_tables) {
    pt_ptr = static_cast<const ProgramTablesBlob*>(
        snapshot.decoded_prog_tables.get());
  } else {
    const std::string_view raw = snapshot.RawView();
    if (static_cast<size_t>(snapshot.prog_offset) + snapshot.prog_size >
        raw.size()) {
      return abort_all();
    }
    const std::string_view prog_bytes(raw.data() + snapshot.prog_offset,
                                      snapshot.prog_size);
    if (!DecodeProgramTables(prog_bytes, pt_storage)) {
      return abort_all();
    }
    pt_ptr = &pt_storage;
  }
  const ProgramTablesBlob& pt = *pt_ptr;

  program.m_HasConstFor = program.m_HasConstFor || pt.has_const_for;
  // Each dependency is hydrated separately. Never publish package costs back
  // into the shared std snapshot when this graph imports more std modules.
  if (pt.alias_result_positions > SIZE_MAX - program.m_AliasResultPositions) {
    return abort_all();
  }
  if (!pkg_mode) {
    program.m_StdResultPositions +=
        static_cast<size_t>(pt.alias_result_positions);
  }
  program.m_AliasResultPositions +=
      static_cast<size_t>(pt.alias_result_positions);
  program.m_TypeNameBytesFull += static_cast<size_t>(pt.type_name_bytes_spent);


  if (!snapshot_internal::HydrateNominalTables(ctx, *hydration, pt) ||
      !snapshot_internal::HydrateConformanceAndChecks(ctx, pt)) {
    return abort_all();
  }
  if (strict_completeness &&
      !snapshot_internal::CheckHydrationCompleteness(ctx)) {
    return abort_all(ctx.abort_why.empty() ? nullptr : ctx.abort_why.c_str());
  }

  program.m_HasSnapshotHydrated =
      program.m_HasSnapshotHydrated || (hydrated_count > 0);
  if (hydrated_count > 0 && hydration) {
    for (size_t i = 0;
         i < program.m_Units.size() && i < hydration->unit_fixups.size(); ++i) {
      if (program.m_Units[i] && is_target_unit(i, *program.m_Units[i])) {
        hydration->unit_fixups[i].reset();
      }
    }
    const bool has_pending_fixups = [&]() {
      for (size_t i = 0;
           i < program.m_Units.size() && i < hydration->unit_fixups.size(); ++i) {
        if (program.m_Units[i] && program.m_Units[i]->m_SnapshotHydrated &&
            hydration->unit_fixups[i]) {
          return true;
        }
      }
      return false;
    }();
    if (has_pending_fixups) {
      program.m_SnapshotHydration = std::move(hydration);
    } else if (!hydration->export_routes.empty()) {
      auto keep_routes = std::make_shared<StdSnapshotHydration>();
      keep_routes->export_routes = std::move(hydration->export_routes);
      program.m_SnapshotHydration = std::move(keep_routes);
    }
  }

  return hydrated_count;
}

}  // namespace

size_t HydrateStdSnapshotProgram(Program& program,
                                 const StdSnapshot& snapshot) {
  return HydrateSnapshotImpl(program, snapshot, {}, false);
}

size_t HydratePackageSnapshotProgram(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    bool require_surface_match) {
  if (snapshot.package_id.empty()) {
    return 0;
  }
  if (!upstream_states.empty() ||
      (require_surface_match && !snapshot.upstream_deps.empty())) {
    if (!PackageSnapshotDepsMatch(snapshot.upstream_deps, upstream_states)) {
      for (auto& u : program.m_Units) {
        if (u && !u->m_ShippedStd && u->m_PackageId == snapshot.package_id) {
          u->m_SnapshotHydrated = false;
        }
      }
      return 0;
    }
  }
  return HydrateSnapshotImpl(program, snapshot.bundle, snapshot.package_id,
                             true);
}

bool HydratePackageSnapshotUnits(
    const PackageSnapshot& snapshot, const fs::path& package_root,
    Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    bool require_surface_match, int64_t now_ns) {
  std::unordered_map<std::string, Digest> verified_std;
  const auto& std_root = ShippedStdRoot();
  if (snapshot.package_id.empty() || snapshot.bundle.units.empty() ||
      std_root.empty() ||
      !PackageInputsFresh(snapshot, std_root, package_root, now_ns,
                          verified_std)) {
    return false;
  }
  const size_t base_units = program.m_Units.size();
  const size_t base_order = program.m_Order.size();
  auto prev_hydration = program.m_SnapshotHydration;
  auto rollback = [&]() -> bool {
    program.m_Units.resize(base_units);
    program.m_Order.resize(base_order);
    program.m_SnapshotHydration = std::move(prev_hydration);
    program.m_HasSnapshotHydrated =
        std::any_of(program.m_Units.begin(), program.m_Units.end(),
                    [](const auto& u) { return u && u->m_SnapshotHydrated; });
    return false;
  };

  auto hydration = std::make_shared<StdSnapshotHydration>();
  hydration->unit_fixups.resize(base_units + snapshot.bundle.units.size());
  if (prev_hydration) {
    hydration->export_routes = prev_hydration->export_routes;
  }
  std::set<std::tuple<std::string, std::string, std::string, std::string>>
      seen_routes;
  for (const auto& route : hydration->export_routes) {
    seen_routes.emplace(route.m_FromModule, route.m_SymbolName,
                        route.m_TargetModule, route.m_TargetSymbol);
  }
  for (const auto& route : snapshot.bundle.export_routes) {
    if (seen_routes
            .emplace(route.m_FromModule, route.m_SymbolName, route.m_TargetModule,
                     route.m_TargetSymbol)
            .second) {
      hydration->export_routes.push_back(route);
    }
  }

  StringUnorderedMap<size_t> by_mod;
  for (size_t i = 0; i < base_units; ++i) {
    if (program.m_Units[i] && !program.m_Units[i]->m_Module.m_Name.empty()) {
      by_mod.try_emplace(program.m_Units[i]->m_Module.m_Name, i);
    }
  }

  for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
    const auto& u_idx = snapshot.bundle.units[si];
    if (!ValidExportRelPath(u_idx.rel_path)) {
      return rollback();
    }
    const fs::path full_path = package_root.empty()
                                   ? fs::path(u_idx.rel_path)
                                   : (package_root / u_idx.rel_path);
    if (!package_root.empty()) {
      FileStatMeta dummy{};
      if (!VerifyStdSnapshotUnitFresh(u_idx, full_path, now_ns, dummy)) {
        return rollback();
      }
    }
    auto unit = std::make_unique<Unit>();
    unit->m_Storage = std::make_unique<Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_PackageId = snapshot.package_id;
    unit->m_RuntimePath = u_idx.runtime_path;
    unit->m_ShippedStd = false;
    unit->m_SnapshotHydrated = true;

    StdSnapshotUnitFixups fixups;
    if (!snapshot.bundle.DecodeUnit(si, full_path, *unit->m_Source, unit->m_Module,
                                    unit->m_InactiveSpans, fixups)) {
      return rollback();
    }
    const size_t new_idx = program.m_Units.size();
    by_mod[unit->m_Module.m_Name] = new_idx;
    hydration->unit_fixups[new_idx] = std::move(fixups);
    program.m_Units.push_back(std::move(unit));
  }

  for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
    const size_t idx = base_units + si;
    auto& u = *program.m_Units[idx];
    for (const auto& imp : u.m_Module.m_Imports) {
      if (const auto it = by_mod.find(imp.m_Path); it != by_mod.end()) {
        u.m_Imports.emplace(imp.m_Path, it->second);
      }
    }
    for (const auto& dep_mod : snapshot.bundle.units[si].dep_modules) {
      if (const auto it = by_mod.find(dep_mod); it != by_mod.end()) {
        u.m_Imports.try_emplace(dep_mod, it->second);
      }
    }
  }

  // Topological post-order across decoded package units.
  std::vector<uint8_t> vis(snapshot.bundle.units.size(), 0);
  auto dfs = [&](auto& self, size_t si) -> bool {
    if (vis[si] == 2) {
      return true;
    }
    if (vis[si] == 1) {
      return false;
    }
    vis[si] = 1;
    for (const auto& dep_mod : snapshot.bundle.units[si].dep_modules) {
      if (const auto s_opt = snapshot.bundle.FindModule(dep_mod)) {
        if (!self(self, *s_opt)) {
          return false;
        }
      }
    }
    vis[si] = 2;
    program.m_Order.push_back(base_units + si);
    return true;
  };
  for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
    if (!dfs(dfs, si)) {
      return rollback();
    }
  }

  program.m_SnapshotHydration = std::move(hydration);
  const size_t hydrated = HydratePackageSnapshotProgram(
      program, snapshot, upstream_states, require_surface_match);
  if (hydrated != snapshot.bundle.units.size()) {
    return rollback();
  }
  return true;
}

}  // namespace Agni
