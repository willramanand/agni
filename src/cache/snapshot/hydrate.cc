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
#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/snapshot/source_stamp.h"
#include "cache/surface_dependencies.h"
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
  if (!fixup.fn || !fixup.poll || !fixup.fn->async_function ||
      fixup.fn->async_poll) {
    return false;
  }
  fixup.poll->async_body = fixup.fn;
  fixup.fn->async_poll = fixup.poll.get();
  program.async_polls.push_back(std::move(fixup.poll));
  return true;
}

namespace {

size_t HydrateSnapshotImpl(Program& program, const StdSnapshot& snapshot,
                           std::string_view pkg_id_filter,
                           bool strict_completeness) {
  auto hydration = std::move(program.snapshot_hydration);
  program.snapshot_hydration.reset();

  const bool pkg_mode = !pkg_id_filter.empty();
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return pkg_mode ? (!u.shipped_std && u.package_id == pkg_id_filter)
                    : (u.shipped_std && idx > 0);
  };

  const bool saved_has_const_for = program.has_const_for;
  const size_t saved_std_res_pos = program.std_result_positions;
  const size_t saved_alias_res_pos = program.alias_result_positions;
  const size_t saved_type_name_bytes = program.type_name_bytes_full;
  const size_t saved_inst_name_bytes = program.instance_name_bytes;
  const bool saved_had_structures = (program.structures != nullptr);
  const bool saved_had_enums = (program.enumerations != nullptr);
  const bool saved_had_layouts = (program.nominal_layouts != nullptr);
  const bool saved_had_depths = (program.nominal_depths != nullptr);
  const bool saved_had_body_checks = (program.non_root_body_checks != nullptr);
  const size_t saved_async_polls_size = program.async_polls.size();
  const size_t saved_closure_envs_size = program.closure_environments.size();
  const size_t saved_struct_insts_size = program.structure_instances.size();
  const size_t saved_enum_insts_size = program.enumeration_instances.size();
  const size_t saved_tuples_size = program.tuple_structures.size();
  const size_t saved_results_size = program.result_shapes.size();
  const size_t saved_cfor_size =
      program.non_root_body_checks
          ? program.non_root_body_checks->const_for_reqs.size()
          : 0;
  const size_t saved_gedge_size =
      program.non_root_body_checks
          ? program.non_root_body_checks->generic_edges.size()
          : 0;
  const size_t saved_sassert_size =
      program.non_root_body_checks
          ? program.non_root_body_checks->static_assert_reqs.size()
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
    program.async_polls.resize(saved_async_polls_size);
    program.closure_environments.resize(saved_closure_envs_size);
    program.structure_instances.resize(saved_struct_insts_size);
    program.enumeration_instances.resize(saved_enum_insts_size);
    program.tuple_structures.resize(saved_tuples_size);
    program.result_shapes.resize(saved_results_size);
    if (!saved_had_body_checks) {
      program.non_root_body_checks.reset();
    } else if (program.non_root_body_checks) {
      program.non_root_body_checks->const_for_reqs.resize(saved_cfor_size);
      program.non_root_body_checks->generic_edges.resize(saved_gedge_size);
      program.non_root_body_checks->static_assert_reqs.resize(
          saved_sassert_size);
    }
    if (!saved_had_structures) {
      program.structures.reset();
    }
    if (!saved_had_enums) {
      program.enumerations.reset();
    }
    if (!saved_had_layouts) {
      program.nominal_layouts.reset();
    }
    if (!saved_had_depths) {
      program.nominal_depths.reset();
    }
    program.has_const_for = saved_has_const_for;
    program.std_result_positions = saved_std_res_pos;
    program.alias_result_positions = saved_alias_res_pos;
    program.type_name_bytes_full = saved_type_name_bytes;
    program.instance_name_bytes = saved_inst_name_bytes;

    for (size_t i = 0; i < program.units.size(); ++i) {
      auto& u = program.units[i];
      if (!pkg_mode || is_target_unit(i, *u)) {
        u->snapshot_hydrated = false;
      }
    }
    program.has_snapshot_hydrated =
        std::any_of(program.units.begin(), program.units.end(),
                    [](const auto& u) { return u && u->snapshot_hydrated; });
    if (pkg_mode && program.has_snapshot_hydrated && hydration) {
      program.snapshot_hydration = std::move(hydration);
    }
    return 0;
  };

  if (!hydration || hydration->any_stale_on_disk ||
      hydration->unit_fixups.size() != program.units.size()) {
    return abort_all();
  }

  // 1. Propagate transitive validity in dependency post-order
  // (`program.order`).
  //    All-or-nothing atomicity: if ANY unit that was decoded from the snapshot
  //    cannot be hydrated (missing fixup or unhydrated dependency), cancel
  //    hydration cleanly.
  for (const size_t idx : program.order) {
    auto& u = *program.units[idx];
    // Package and std snapshots share the loader's fixup table. Leave
    // other packages pending for their own pass in dependency order.
    if (!u.snapshot_hydrated || (pkg_mode && !is_target_unit(idx, u)) ||
        (!pkg_mode && idx > 0 && !u.shipped_std && !u.package_id.empty())) {
      continue;
    }
    if (!is_target_unit(idx, u) || !hydration->unit_fixups[idx]) {
      return abort_all();
    }
    for (const auto& [_, dep_idx] : u.imports) {
      if (dep_idx >= program.units.size()) {
        return abort_all();
      }
      const auto& dep = *program.units[dep_idx];
      if (is_target_unit(dep_idx, dep) ? !dep.snapshot_hydrated : !pkg_mode) {
        return abort_all();
      }
    }
    for (const auto& [_, sym] : u.imported_symbols) {
      if (sym.unit >= program.units.size()) {
        return abort_all();
      }
      const auto& dep = *program.units[sym.unit];
      if (is_target_unit(sym.unit, dep) ? !dep.snapshot_hydrated : !pkg_mode) {
        return abort_all();
      }
    }
  }

  // Build `live_by_mod` for hydrated target units (plus live upstream units in
  // package mode).
  StringUnorderedMap<size_t> live_by_mod;
  size_t hydrated_count = 0;
  for (size_t i = 0; i < program.units.size(); ++i) {
    const auto& u = *program.units[i];
    if (u.snapshot_hydrated && is_target_unit(i, u)) {
      if (u.module.name.empty() || !snapshot.FindModule(u.module.name)) {
        return abort_all();
      }
      live_by_mod.emplace(u.module.name, i);
      ++hydrated_count;
    }
  }
  if (hydrated_count == 0) {
    program.snapshot_hydration = std::move(hydration);
    return 0;
  }
  if (pkg_mode) {
    for (size_t i = 0; i < program.units.size(); ++i) {
      const auto& u = *program.units[i];
      if (!is_target_unit(i, u) && !u.module.name.empty()) {
        live_by_mod.try_emplace(u.module.name, i);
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

  program.has_const_for = program.has_const_for || pt.has_const_for;
  // Each dependency is hydrated separately. Never publish package costs back
  // into the shared std snapshot when this graph imports more std modules.
  if (pt.alias_result_positions > SIZE_MAX - program.alias_result_positions) {
    return abort_all();
  }
  if (!pkg_mode) {
    program.std_result_positions +=
        static_cast<size_t>(pt.alias_result_positions);
  }
  program.alias_result_positions +=
      static_cast<size_t>(pt.alias_result_positions);
  program.type_name_bytes_full += static_cast<size_t>(pt.type_name_bytes_spent);


  if (!snapshot_internal::HydrateNominalTables(ctx, *hydration, pt) ||
      !snapshot_internal::HydrateConformanceAndChecks(ctx, pt)) {
    return abort_all();
  }
  if (strict_completeness &&
      !snapshot_internal::CheckHydrationCompleteness(ctx)) {
    return abort_all(ctx.abort_why.empty() ? nullptr : ctx.abort_why.c_str());
  }

  program.has_snapshot_hydrated =
      program.has_snapshot_hydrated || (hydrated_count > 0);
  if (hydrated_count > 0 && hydration) {
    for (size_t i = 0;
         i < program.units.size() && i < hydration->unit_fixups.size(); ++i) {
      if (program.units[i] && is_target_unit(i, *program.units[i])) {
        hydration->unit_fixups[i].reset();
      }
    }
    const bool has_pending_fixups = [&]() {
      for (size_t i = 0;
           i < program.units.size() && i < hydration->unit_fixups.size(); ++i) {
        if (program.units[i] && program.units[i]->snapshot_hydrated &&
            hydration->unit_fixups[i]) {
          return true;
        }
      }
      return false;
    }();
    if (has_pending_fixups) {
      program.snapshot_hydration = std::move(hydration);
    } else if (!hydration->export_routes.empty()) {
      auto keep_routes = std::make_shared<StdSnapshotHydration>();
      keep_routes->export_routes = std::move(hydration->export_routes);
      program.snapshot_hydration = std::move(keep_routes);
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
      for (auto& u : program.units) {
        if (u && !u->shipped_std && u->package_id == snapshot.package_id) {
          u->snapshot_hydrated = false;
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
  const size_t base_units = program.units.size();
  const size_t base_order = program.order.size();
  auto prev_hydration = program.snapshot_hydration;
  auto rollback = [&]() -> bool {
    program.units.resize(base_units);
    program.order.resize(base_order);
    program.snapshot_hydration = std::move(prev_hydration);
    program.has_snapshot_hydrated =
        std::any_of(program.units.begin(), program.units.end(),
                    [](const auto& u) { return u && u->snapshot_hydrated; });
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
    if (program.units[i] && !program.units[i]->module.name.empty()) {
      by_mod.try_emplace(program.units[i]->module.name, i);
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
    unit->storage = std::make_unique<Source>();
    unit->source = unit->storage.get();
    unit->package_id = snapshot.package_id;
    unit->runtime_path = u_idx.runtime_path;
    unit->shipped_std = false;
    unit->snapshot_hydrated = true;

    StdSnapshotUnitFixups fixups;
    if (!snapshot.bundle.DecodeUnit(si, full_path, *unit->source, unit->module,
                                    unit->inactive_spans, fixups)) {
      return rollback();
    }
    const size_t new_idx = program.units.size();
    by_mod[unit->module.name] = new_idx;
    hydration->unit_fixups[new_idx] = std::move(fixups);
    program.units.push_back(std::move(unit));
  }

  for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
    const size_t idx = base_units + si;
    auto& u = *program.units[idx];
    for (const auto& imp : u.module.imports) {
      if (const auto it = by_mod.find(imp.path); it != by_mod.end()) {
        u.imports.emplace(imp.path, it->second);
      }
    }
    for (const auto& dep_mod : snapshot.bundle.units[si].dep_modules) {
      if (const auto it = by_mod.find(dep_mod); it != by_mod.end()) {
        u.imports.try_emplace(dep_mod, it->second);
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
    program.order.push_back(base_units + si);
    return true;
  };
  for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
    if (!dfs(dfs, si)) {
      return rollback();
    }
  }

  program.snapshot_hydration = std::move(hydration);
  const size_t hydrated = HydratePackageSnapshotProgram(
      program, snapshot, upstream_states, require_surface_match);
  if (hydrated != snapshot.bundle.units.size()) {
    return rollback();
  }
  return true;
}

}  // namespace Agni
