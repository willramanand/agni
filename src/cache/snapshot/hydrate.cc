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

#include "base/digest.h"
#include "base/file_metadata.h"
#include "base/string_hash.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/snapshot/source_stamp.h"
#include "cache/surface_dependencies.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/body_checks.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/storage_layout.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "platform/environment.h"
#include "source/shipped_std.h"
#include "source/source_file.h"

namespace crux {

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

bool attach_std_async_poll(Program& program,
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
    if (why && EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                   std::optional<std::string>("1")) {
      std::fprintf(stderr, "[pkg-snap] abort_all: %s\n", why);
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
      if (u.module.name.empty() || !snapshot.find_module(u.module.name)) {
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

  // Helpers to resolve references into `live_by_mod`.
  auto resolve_unit = [&](const SnapUnitRef& ref) -> Unit* {
    if (ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    return it == live_by_mod.end() ? nullptr : program.units[it->second].get();
  };
  auto resolve_iface =
      [&](const SnapIfaceRef& ref) -> std::pair<Unit*, const Interface*> {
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
  };
  auto resolve_fn = [&](const SnapFnRef& ref) -> Function* {
    if (ref.kind == 0 || ref.module_name.empty()) {
      return nullptr;
    }
    const auto it = live_by_mod.find(ref.module_name);
    if (it == live_by_mod.end()) {
      return nullptr;
    }
    Unit* u = program.units[it->second].get();
    return ResolveUnitFn(*u, ref);
  };
  auto resolve_const = [&](const SnapConstRef& ref) -> const Constant* {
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
  };

  auto save_map_write = [&](auto& mp, const auto& key, auto new_val) {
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
  };

  // G5.0: attach every hydrated async fn's poll first, so kind-3 fn refs (an
  // `await` of a generic async fn's instance names its poll) resolve in any
  // unit's fixups below.
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!program.units[i]->snapshot_hydrated ||
        !is_target_unit(i, *program.units[i])) {
      continue;
    }
    for (auto& a : hydration->unit_fixups[i]->async_fns) {
      Function* fn_ptr = a.fn;
      if (!attach_std_async_poll(program, a)) {
        return abort_all();
      }
      undo_steps.emplace_back([fn_ptr]() { fn_ptr->async_poll = nullptr; });
    }
  }

  // 2. Apply all per-unit pointer fixups and populate base
  // structures/enumerations/sealed/const.
  if (!program.structures) {
    program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
  }
  if (!program.enumerations) {
    program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  }
  if (!program.nominal_layouts) {
    program.nominal_layouts =
        std::make_unique<StringUnorderedMap<StorageLayout>>();
  }
  if (!program.nominal_depths) {
    program.nominal_depths = std::make_unique<StringUnorderedMap<size_t>>();
  }

  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!program.units[i]->snapshot_hydrated ||
        !is_target_unit(i, *program.units[i])) {
      continue;
    }
    auto& u = *program.units[i];
    const auto& fx = *hydration->unit_fixups[i];

    for (auto& g : u.module.globals) {
      if (g.is_static) {
        g.unit = i;
      }
    }
    for (const auto& mod_name : fx.implicit_import_modules) {
      if (Unit* im = resolve_unit({mod_name})) {
        u.implicit_import_uses.push_back(&im->module);
      } else {
        return abort_all();
      }
    }
    for (const auto& f : fx.struct_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.module.structures.size()) {
        return abort_all();
      }
      u.module.structures[f.struct_idx].destructor = fn;
    }
    for (const auto& f : fx.struct_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.struct_idx >= u.module.structures.size()) {
        return abort_all();
      }
      u.module.structures[f.struct_idx].generic_unit = gu;
    }
    for (const auto& f : fx.struct_closures) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.module.structures.size()) {
        return abort_all();
      }
      u.module.structures[f.struct_idx].closure = fn;
    }
    for (const auto& f : fx.enum_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.enum_idx >= u.module.enumerations.size()) {
        return abort_all();
      }
      u.module.enumerations[f.enum_idx].destructor = fn;
    }
    for (const auto& f : fx.enum_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.enum_idx >= u.module.enumerations.size()) {
        return abort_all();
      }
      u.module.enumerations[f.enum_idx].generic_unit = gu;
    }
    for (const auto& f : fx.generic_param_ifaces) {
      f.param->interfaces.clear();
      f.param->interfaces.reserve(f.ifaces.size());
      for (const auto& ref : f.ifaces) {
        const auto resolved = resolve_iface(ref);
        if (!resolved.second) {
          return abort_all();
        }
        f.param->interfaces.push_back(resolved);
      }
    }
    for (const auto& f : fx.value_requirements) {
      auto& site = *f.requirement;
      site.unit = resolve_unit(f.unit);
      if (!site.unit || site.span.start >= site.span.end ||
          site.span.end > site.unit->source->text.size()) {
        return abort_all();
      }
    }
    for (const auto& f : fx.result_members) {
      const auto* target = resolve_fn(f.target);
      if (!target || f.member->parameter >= target->generics.size()) {
        return abort_all();
      }
      f.member->target = target;
    }
    for (const auto& f : fx.fn_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.fn->bound_interface = resolve_iface(f.bound_iface).second;
        if (!f.fn->bound_interface) {
          return abort_all();
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.fn->dyn_interface = resolve_iface(f.dyn_iface).second;
        if (!f.fn->dyn_interface) {
          return abort_all();
        }
      }
      if (f.default_template.kind != 0) {
        f.fn->default_template = resolve_fn(f.default_template);
        if (!f.fn->default_template) {
          return abort_all();
        }
      }
    }
    for (const auto& f : fx.expr_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.expr->bound_interface = resolve_iface(f.bound_iface).second;
        if (!f.expr->bound_interface) {
          return abort_all();
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.expr->dyn_interface = resolve_iface(f.dyn_iface).second;
        if (!f.expr->dyn_interface) {
          return abort_all();
        }
      }
      if (f.instance_call) {
        Function* g = resolve_fn(f.instance_call->first);
        if (!g) {
          return abort_all();
        }
        auto ic = std::make_shared<InstanceCall>();
        ic->generic = g;
        ic->args = f.instance_call->second;
        f.expr->instance_call = std::move(ic);
      }
      if (f.has_dyn_slot_calls) {
        auto vec = std::make_shared<
            std::vector<std::shared_ptr<const InstanceCall>>>();
        vec->resize(f.dyn_slot_calls.size());
        for (size_t k = 0; k < f.dyn_slot_calls.size(); ++k) {
          if (f.dyn_slot_calls[k]) {
            Function* g = resolve_fn(f.dyn_slot_calls[k]->first);
            if (!g) {
              return abort_all();
            }
            auto ic = std::make_shared<InstanceCall>();
            ic->generic = g;
            ic->args = f.dyn_slot_calls[k]->second;
            (*vec)[k] = std::move(ic);
          }
        }
        f.expr->dyn_slot_calls = std::move(vec);
      }
    }

    // Register unit's declared structures, enumerations, sealed methods,
    // const_functions.
    for (auto& st : u.module.structures) {
      if (!st.poisoned && !st.type.name.empty()) {
        save_map_write(*program.structures, st.type.name, &st);
      }
    }
    for (auto& en : u.module.enumerations) {
      if (!en.poisoned && !en.type.name.empty()) {
        save_map_write(*program.enumerations, en.type.name, &en);
      }
    }
    for (auto& fn : u.module.functions) {
      if (fn.const_fn && !fn.poisoned) {
        save_map_write(program.const_functions, fn.link_name, &fn);
      }
      if (fn.sealed_builtin && !fn.poisoned) {
        const auto dot = fn.name.rfind('.');
        if (dot != std::string::npos) {
          std::string method = fn.name.substr(dot + 1);
          auto& bucket = program.sealed_methods[method];
          if (std::ranges::find(bucket, &fn) == bucket.end()) {
            const size_t prev_sz = bucket.size();
            bucket.push_back(&fn);
            undo_steps.emplace_back(
                [&program, method = std::move(method), prev_sz]() {
                  if (prev_sz == 0) {
                    program.sealed_methods.erase(method);
                  } else if (auto it = program.sealed_methods.find(method);
                             it != program.sealed_methods.end()) {
                    it->second.resize(prev_sz);
                  }
                });
          }
        }
      }
    }
  }

  // 3. Decode & hydrate Program-level tables filtered strictly to
  // `live_by_mod`.
  ProgramTablesBlob pt_storage;
  const ProgramTablesBlob* pt_ptr = nullptr;
  if (snapshot.raw_bytes.empty() && snapshot.decoded_prog_tables) {
    pt_ptr = static_cast<const ProgramTablesBlob*>(
        snapshot.decoded_prog_tables.get());
  } else {
    const std::string_view raw = snapshot.raw_view();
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

  Unit* fallback_std_unit = nullptr;
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (program.units[i]->snapshot_hydrated &&
        is_target_unit(i, *program.units[i])) {
      fallback_std_unit = program.units[i].get();
      break;
    }
  }

  auto decode_struct_list = [&](const std::vector<RawProgramEntry>& src,
                                std::vector<std::unique_ptr<Structure>>& dst,
                                bool count_name_bytes,
                                bool is_tuple_list = false) -> bool {
    for (const auto& entry : src) {
      if (!AllReqsLive(entry.req_modules, live_by_mod)) {
        continue;
      }
      BinReader br(entry.payload.data(), entry.payload.size());
      if (!br.ReadStringTable()) {
        return false;
      }
      auto made = std::make_unique<Structure>();
      AstReader ar{br, nullptr, &live_by_mod, &program};
      ar.ReadStructure(*made, true, 0,
                       is_tuple_list ? fallback_std_unit : nullptr);
      if (br.failed_ || br.Remaining() != 0) {
        return false;
      }
      if (program.structures->contains(made->type.name)) {
        continue;
      }
      if (count_name_bytes) {
        program.instance_name_bytes += made->type.name.str().size();
      }
      save_map_write(*program.structures, made->type.name, made.get());
      dst.push_back(std::move(made));
    }
    return true;
  };
  auto decode_enum_list = [&](const std::vector<RawProgramEntry>& src,
                              std::vector<std::unique_ptr<Enumeration>>& dst,
                              bool count_name_bytes, bool key_by_name) -> bool {
    for (const auto& entry : src) {
      if (!AllReqsLive(entry.req_modules, live_by_mod)) {
        continue;
      }
      BinReader br(entry.payload.data(), entry.payload.size());
      if (!br.ReadStringTable()) {
        return false;
      }
      auto made = std::make_unique<Enumeration>();
      AstReader ar{br, nullptr, &live_by_mod, &program};
      ar.ReadEnumeration(*made, true, 0);
      if (br.failed_ || br.Remaining() != 0) {
        return false;
      }
      if (key_by_name && fallback_std_unit &&
          !live_by_mod.contains(made->module_name)) {
        made->module_name = fallback_std_unit->module.name;
      }
      const auto& ekey = key_by_name ? TypeName(made->name) : made->type.name;
      if (program.enumerations->contains(ekey)) {
        continue;
      }
      if (count_name_bytes) {
        program.instance_name_bytes += made->type.name.str().size();
      }
      save_map_write(*program.enumerations, ekey, made.get());
      dst.push_back(std::move(made));
    }
    return true;
  };

  // Closure envs first: a generic closure's env instance resolves its template
  // by name.
  if (!decode_struct_list(pt.closure_environments, program.closure_environments,
                          false) ||
      !decode_struct_list(pt.struct_instances, program.structure_instances,
                          true) ||
      !decode_enum_list(pt.enum_instances, program.enumeration_instances, true,
                        false) ||
      !decode_struct_list(pt.tuple_structures, program.tuple_structures, true,
                          true) ||
      !decode_enum_list(pt.result_shapes, program.result_shapes, false, true)) {
    return abort_all();
  }
  // G5.0: link each hydrated async fn to its operation type (decoded just above
  // as a `closure_environments` entry whose `async_fn` already names that fn).
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!program.units[i]->snapshot_hydrated ||
        !is_target_unit(i, *program.units[i])) {
      continue;
    }
    for (const auto& a : hydration->unit_fixups[i]->async_fns) {
      const auto found = program.structures->find(a.op.env_name);
      Structure* op =
          found == program.structures->end() ? nullptr : found->second;
      if (!op || op->async_fn != a.fn || op->instance_of ||
          op->module_name != a.op.module_name) {
        return abort_all();
      }
      Function* fn_ptr = a.fn;
      fn_ptr->async_op = op;
      undo_steps.emplace_back([fn_ptr]() { fn_ptr->async_op = nullptr; });
    }
  }

  // Nominal layouts & depths for hydrated structures / enumerations.
  for (const auto& [k, lay] : pt.nominal_layouts) {
    if (k.empty() || lay.align == 0) {
      return abort_all();
    }
    if (program.structures->contains(k) || program.enumerations->contains(k)) {
      save_map_write(*program.nominal_layouts, k, lay);
    }
  }
  for (const auto& [k, d] : pt.nominal_depths) {
    if (k.empty()) {
      return abort_all();
    }
    if (program.structures->contains(k) || program.enumerations->contains(k)) {
      save_map_write(*program.nominal_depths, k, static_cast<size_t>(d));
    }
  }

  // Conformances
  for (const auto& entry : pt.conformances) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t head_count = br.Count(kMaxVecItems, 2);
    if (br.failed_ || !iface) {
      return abort_all();
    }
    Program::ConformanceHeads heads;
    for (size_t h = 0; h < head_count; ++h) {
      const auto specialization = br.ReadString();
      const size_t pn = br.Count(kMaxVecItems, 1);
      if (br.failed_ || !pn || heads.contains(specialization)) {
        return abort_all();
      }
      auto& conditions = heads[specialization];
      conditions.resize(pn);
      for (auto& bounds : conditions) {
        const size_t bn = br.Count(kMaxVecItems, 2);
        if (br.failed_) {
          return abort_all();
        }
        bounds.resize(bn);
        for (auto& [bound, arguments] : bounds) {
          bound = resolve_iface(ar.ReadIfaceRef()).second;
          const size_t n = br.Count(kMaxVecItems, 4);
          if (br.failed_ || !bound || n > bound->generics.size()) {
            return abort_all();
          }
          arguments.resize(n);
          for (auto& argument : arguments) {
            ar.ReadType(argument, false);
            if (br.failed_) {
              return abort_all();
            }
          }
        }
      }
    }
    if (br.Remaining() != 0) {
      return abort_all();
    }
    if (program.conformances.emplace(iface, target).second) {
      undo_steps.emplace_back([&program, iface, t = target]() {
        program.conformances.erase({iface, t});
      });
    }
    if (!heads.empty()) {
      auto ckey = std::pair{iface, target};
      const auto cit = program.conformance_conditions.find(ckey);
      if (cit == program.conformance_conditions.end()) {
        undo_steps.emplace_back(
            [&program, ckey]() { program.conformance_conditions.erase(ckey); });
      } else {
        auto prev_heads =
            std::make_shared<Program::ConformanceHeads>(cit->second);
        undo_steps.emplace_back(
            [&program, ckey, prev_heads = std::move(prev_heads)]() mutable {
              program.conformance_conditions[ckey] = std::move(*prev_heads);
            });
      }
      program.conformance_conditions[ckey].merge(heads);
      if (!heads.empty()) {
        return abort_all();
      }
    }
  }
  for (const auto& entry : pt.associated_types) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t n = br.Count(kMaxVecItems, 4);
    if (br.failed_ || !iface) {
      return abort_all();
    }
    auto akey = std::pair{iface, target};
    const auto ait = program.associated_types.find(akey);
    if (ait == program.associated_types.end()) {
      undo_steps.emplace_back(
          [&program, akey]() { program.associated_types.erase(akey); });
    } else {
      auto prev_mp =
          std::make_shared<std::decay_t<decltype(ait->second)>>(ait->second);
      undo_steps.emplace_back(
          [&program, akey, prev_mp = std::move(prev_mp)]() mutable {
            program.associated_types[akey] = std::move(*prev_mp);
          });
    }
    auto& mp = program.associated_types[akey];
    for (size_t i = 0; i < n; ++i) {
      std::string aname = br.ReadString();
      Type t;
      ar.ReadType(t, false);
      if (br.failed_) {
        return abort_all();
      }
      mp.emplace(std::move(aname), std::move(t));
    }
  }
  for (const auto& entry : pt.associated_consts) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t n = br.Count(kMaxVecItems, 2);
    if (br.failed_ || !iface) {
      return abort_all();
    }
    auto ackey = std::pair{iface, target};
    const auto acit = program.associated_consts.find(ackey);
    if (acit == program.associated_consts.end()) {
      undo_steps.emplace_back(
          [&program, ackey]() { program.associated_consts.erase(ackey); });
    } else {
      auto prev_mp =
          std::make_shared<std::decay_t<decltype(acit->second)>>(acit->second);
      undo_steps.emplace_back(
          [&program, ackey, prev_mp = std::move(prev_mp)]() mutable {
            program.associated_consts[ackey] = std::move(*prev_mp);
          });
    }
    auto& mp = program.associated_consts[ackey];
    for (size_t i = 0; i < n; ++i) {
      std::string cname = br.ReadString();
      const Constant* c = resolve_const(ar.ReadConstRef());
      if (br.failed_ || !c) {
        return abort_all();
      }
      mp.emplace(std::move(cname), c);
    }
  }
  for (const auto& entry : pt.conformance_methods) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const std::string args_text = br.ReadString();
    const std::string req = br.ReadString();
    Function* fn = resolve_fn(ar.ReadFnRef());
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !iface || !fn || !home) {
      return abort_all();
    }
    auto mkey = std::tuple{iface, target, args_text, req};
    if (program.conformance_methods.emplace(mkey, std::pair{fn, &home->module})
            .second) {
      undo_steps.emplace_back([&program, mkey = std::move(mkey)]() {
        program.conformance_methods.erase(mkey);
      });
    }
  }
  for (const auto& entry : pt.conformance_homes) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const std::string args_text = br.ReadString();
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !iface || !home) {
      return abort_all();
    }
    auto hkey = std::tuple{iface, target, args_text};
    if (program.conformance_homes.emplace(hkey, &home->module).second) {
      undo_steps.emplace_back([&program, hkey = std::move(hkey)]() {
        program.conformance_homes.erase(hkey);
      });
    }
  }
  // Union-merged `Structure::interface_methods` (covers both module-owned
  // structures and instantiated structures; cross-module impls like `std.path`
  // -> `StringView impl PathLike` hydrate cleanly whenever both the struct and
  // home module are live).
  for (const auto& entry : pt.struct_interface_methods) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const std::string struct_name = br.ReadString();
    std::string method_name = br.ReadString();
    Function* fn = resolve_fn(ar.ReadFnRef());
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !fn || !home) {
      return abort_all();
    }
    const auto sit = program.structures->find(struct_name);
    if (sit == program.structures->end() || !sit->second) {
      return abort_all();
    }
    auto& st = *sit->second;
    const bool had_map = (st.interface_methods != nullptr);
    if (!had_map) {
      st.interface_methods = std::make_unique<
          std::map<std::string, std::pair<Function*, const Module*>>>();
    }
    auto mit = st.interface_methods->find(method_name);
    if (mit == st.interface_methods->end()) {
      undo_steps.emplace_back([st_ptr = &st, had_map, method_name]() {
        if (!had_map) {
          st_ptr->interface_methods.reset();
        } else if (st_ptr->interface_methods) {
          st_ptr->interface_methods->erase(method_name);
        }
      });
      st.interface_methods->emplace(std::move(method_name),
                                    std::pair{fn, &home->module});
    } else {
      auto prev_pair = mit->second;
      undo_steps.emplace_back([st_ptr = &st, method_name, prev_pair]() {
        if (st_ptr->interface_methods) {
          (*st_ptr->interface_methods)[method_name] = prev_pair;
        }
      });
      mit->second = {fn, &home->module};
    }
  }

  // Non-root body checks (`const for`, generic call edges, deferred
  // `static_assert`).
  auto checks = program.non_root_body_checks
                    ? program.non_root_body_checks
                    : std::make_shared<ProgramBodyChecks>();
  for (const auto& entry : pt.const_for_reqs) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramConstForReq req;
    req.fn = resolve_fn(ar.ReadFnRef());
    ar.ReadType(req.target, false);
    ar.ReadGenericParam(req.bound);
    req.loop_span = br.ReadSpan();
    req.site_module = br.ReadString();
    req.is_enum = br.ReadBool();
    if (br.failed_ || !req.fn) {
      return abort_all();
    }
    checks->const_for_reqs.push_back(std::move(req));
  }
  for (const auto& entry : pt.generic_edges) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramGenericCallEdge edge;
    edge.caller = resolve_fn(ar.ReadFnRef());
    edge.callee = resolve_fn(ar.ReadFnRef());
    const size_t n = br.Count(kMaxVecItems, 3);
    if (br.failed_ || !edge.caller || !edge.callee) {
      return abort_all();
    }
    edge.args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ar.ReadType(edge.args[i], false);
    }
    if (br.failed_) {
      return abort_all();
    }
    checks->generic_edges.push_back(std::move(edge));
  }
  for (const auto& entry : pt.static_assert_reqs) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return abort_all();
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramStaticAssertReq req;
    req.fn = resolve_fn(ar.ReadFnRef());
    auto cond = ar.ReadOptExpr();
    req.message = br.ReadString();
    req.site_module = br.ReadString();
    if (br.failed_ || !req.fn || !cond) {
      return abort_all();
    }
    req.owned_condition = to_shared_expr(std::move(cond));
    req.condition = req.owned_condition.get();
    checks->static_assert_reqs.push_back(std::move(req));
  }
  program.non_root_body_checks = std::move(checks);

  if (strict_completeness) {
    auto has_conf = [&](const Interface* iface,
                        const std::string& tgt) -> bool {
      if (program.conformances.contains({iface, tgt})) {
        return true;
      }
      if (const auto pipe = tgt.find('|'); pipe != std::string::npos) {
        return program.conformances.contains({iface, tgt.substr(0, pipe)});
      }
      return false;
    };
    for (size_t i = 0; i < program.units.size(); ++i) {
      const auto& u = *program.units[i];
      if (!u.snapshot_hydrated || !is_target_unit(i, u)) {
        continue;
      }
      for (const auto& st : u.module.structures) {
        if (!st.poisoned && st.generics.empty() && !st.type.name.empty()) {
          const std::string& nm = st.type.name.str();
          if (!program.nominal_layouts->contains(nm) ||
              !program.nominal_depths->contains(nm)) {
            return abort_all(("missing_struct_layout_or_depth:" + nm).c_str());
          }
        }
      }
      for (const auto& en : u.module.enumerations) {
        if (!en.poisoned && en.generics.empty() && !en.type.name.empty()) {
          const std::string& nm = en.type.name.str();
          if (!program.nominal_layouts->contains(nm) ||
              !program.nominal_depths->contains(nm)) {
            return abort_all(("missing_enum_layout_or_depth:" + nm).c_str());
          }
        }
      }
      for (const auto& fn : u.module.functions) {
        if (fn.async_function && !fn.poisoned) {
          if (!fn.async_op || !fn.async_poll) {
            return abort_all("missing_async_wiring");
          }
        }
      }
    }
    for (const auto& [key, _] : program.associated_types) {
      if (!has_conf(key.first, key.second)) {
        return abort_all(("missing_conf_for_assoc_type:" + key.second).c_str());
      }
    }
    for (const auto& [key, _] : program.associated_consts) {
      if (!has_conf(key.first, key.second)) {
        return abort_all(
            ("missing_conf_for_assoc_const:" + key.second).c_str());
      }
    }
    for (const auto& [key, _] : program.conformance_conditions) {
      if (!has_conf(key.first, key.second)) {
        return abort_all(("missing_conf_for_cond:" + key.second).c_str());
      }
    }
    for (const auto& [key, _] : program.conformance_homes) {
      const auto& [iface, tgt, args_text] = key;
      bool found = has_conf(iface, tgt);
      if (!found && !args_text.empty()) {
        std::string full_tgt;
        full_tgt.reserve(tgt.size() + 1 + args_text.size());
        full_tgt.append(tgt);
        full_tgt.push_back('|');
        full_tgt.append(args_text);
        found = has_conf(iface, full_tgt);
      }
      if (!found) {
        std::string msg = "missing_conf_for_home:";
        msg.append(tgt);
        msg.push_back('|');
        msg.append(args_text);
        return abort_all(msg.c_str());
      }
    }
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

size_t hydrate_std_snapshot_program(Program& program,
                                    const StdSnapshot& snapshot) {
  return HydrateSnapshotImpl(program, snapshot, {}, false);
}

size_t hydrate_package_snapshot_program(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    bool require_surface_match) {
  if (snapshot.package_id.empty()) {
    return 0;
  }
  if (!upstream_states.empty() ||
      (require_surface_match && !snapshot.upstream_deps.empty())) {
    if (!package_snapshot_deps_match(snapshot.upstream_deps, upstream_states)) {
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

bool hydrate_package_snapshot_units(
    const PackageSnapshot& snapshot, const fs::path& package_root,
    Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    bool require_surface_match, int64_t now_ns) {
  std::unordered_map<std::string, Digest> verified_std;
  const auto& std_root = shipped_std_root();
  if (snapshot.package_id.empty() || snapshot.bundle.units.empty() ||
      std_root.empty() ||
      !package_inputs_fresh(snapshot, std_root, package_root, now_ns,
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
    seen_routes.emplace(route.from_module, route.symbol_name,
                        route.target_module, route.target_symbol);
  }
  for (const auto& route : snapshot.bundle.export_routes) {
    if (seen_routes
            .emplace(route.from_module, route.symbol_name, route.target_module,
                     route.target_symbol)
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
      if (!verify_std_snapshot_unit_fresh(u_idx, full_path, now_ns, dummy)) {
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
    if (!snapshot.bundle.decode_unit(si, full_path, *unit->source, unit->module,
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
      if (const auto s_opt = snapshot.bundle.find_module(dep_mod)) {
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
  const size_t hydrated = hydrate_package_snapshot_program(
      program, snapshot, upstream_states, require_surface_match);
  if (hydrated != snapshot.bundle.units.size()) {
    return rollback();
  }
  return true;
}

}  // namespace crux
