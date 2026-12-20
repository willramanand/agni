#include "cache/snapshot/HydrateInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

bool ApplyUnitFixups(HydrateContext& ctx, StdSnapshotHydration& hydration) {
  Program& program = ctx.program;
  auto& undo_steps = ctx.undo_steps;
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return ctx.is_target_unit(idx, u);
  };
  auto resolve_unit = [&](const SnapUnitRef& ref) {
    return ctx.resolve_unit(ref);
  };
  auto resolve_iface = [&](const SnapIfaceRef& ref) {
    return ctx.resolve_iface(ref);
  };
  auto resolve_fn = [&](const SnapFnRef& ref) {
    return ctx.resolve_fn(ref);
  };
  auto save_map_write = [&](auto& mp, const auto& key, auto new_val) {
    ctx.save_map_write(mp, key, std::move(new_val));
  };
  // G5.0: attach every hydrated async fn's poll first, so kind-3 fn refs (an
  // `await` of a generic async fn's instance names its poll) resolve in any
  // unit's fixups below.
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!program.units[i]->snapshot_hydrated ||
        !is_target_unit(i, *program.units[i])) {
      continue;
    }
    for (auto& a : hydration.unit_fixups[i]->async_fns) {
      Function* fn_ptr = a.fn;
      if (!AttachStdAsyncPoll(program, a)) {
        return false;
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
    const auto& fx = *hydration.unit_fixups[i];

    for (auto& g : u.module.globals) {
      if (g.is_static) {
        g.unit = i;
      }
    }
    for (const auto& mod_name : fx.implicit_import_modules) {
      if (Unit* im = resolve_unit({mod_name})) {
        u.implicit_import_uses.push_back(&im->module);
      } else {
        return false;
      }
    }
    for (const auto& f : fx.struct_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.module.structures.size()) {
        return false;
      }
      u.module.structures[f.struct_idx].destructor = fn;
    }
    for (const auto& f : fx.struct_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.struct_idx >= u.module.structures.size()) {
        return false;
      }
      u.module.structures[f.struct_idx].generic_unit = gu;
    }
    for (const auto& f : fx.struct_closures) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.module.structures.size()) {
        return false;
      }
      u.module.structures[f.struct_idx].closure = fn;
    }
    for (const auto& f : fx.enum_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.enum_idx >= u.module.enumerations.size()) {
        return false;
      }
      u.module.enumerations[f.enum_idx].destructor = fn;
    }
    for (const auto& f : fx.enum_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.enum_idx >= u.module.enumerations.size()) {
        return false;
      }
      u.module.enumerations[f.enum_idx].generic_unit = gu;
    }
    for (const auto& f : fx.generic_param_ifaces) {
      f.param->interfaces.clear();
      f.param->interfaces.reserve(f.ifaces.size());
      for (const auto& ref : f.ifaces) {
        const auto resolved = resolve_iface(ref);
        if (!resolved.second) {
          return false;
        }
        f.param->interfaces.push_back(resolved);
      }
    }
    for (const auto& f : fx.value_requirements) {
      auto& site = *f.requirement;
      site.unit = resolve_unit(f.unit);
      if (!site.unit || site.span.m_Start >= site.span.m_End ||
          site.span.m_End > site.unit->source->m_Text.size()) {
        return false;
      }
    }
    for (const auto& f : fx.result_members) {
      const auto* target = resolve_fn(f.target);
      if (!target || f.member->parameter >= target->generics.size()) {
        return false;
      }
      f.member->target = target;
    }
    for (const auto& f : fx.fn_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.fn->bound_interface = resolve_iface(f.bound_iface).second;
        if (!f.fn->bound_interface) {
          return false;
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.fn->dyn_interface = resolve_iface(f.dyn_iface).second;
        if (!f.fn->dyn_interface) {
          return false;
        }
      }
      if (f.default_template.kind != 0) {
        f.fn->default_template = resolve_fn(f.default_template);
        if (!f.fn->default_template) {
          return false;
        }
      }
    }
    for (const auto& f : fx.expr_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.expr->bound_interface = resolve_iface(f.bound_iface).second;
        if (!f.expr->bound_interface) {
          return false;
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.expr->dyn_interface = resolve_iface(f.dyn_iface).second;
        if (!f.expr->dyn_interface) {
          return false;
        }
      }
      if (f.instance_call) {
        Function* g = resolve_fn(f.instance_call->first);
        if (!g) {
          return false;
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
              return false;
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
  return true;
}

bool HydrateNominalTables(HydrateContext& ctx,
                          const StdSnapshotHydration& hydration,
                          const ProgramTablesBlob& pt) {
  Program& program = ctx.program;
  auto& live_by_mod = ctx.live_by_mod;
  auto& undo_steps = ctx.undo_steps;
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return ctx.is_target_unit(idx, u);
  };
  auto save_map_write = [&](auto& mp, const auto& key, auto new_val) {
    ctx.save_map_write(mp, key, std::move(new_val));
  };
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
    return false;
  }
  // G5.0: link each hydrated async fn to its operation type (decoded just above
  // as a `closure_environments` entry whose `async_fn` already names that fn).
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!program.units[i]->snapshot_hydrated ||
        !is_target_unit(i, *program.units[i])) {
      continue;
    }
    for (const auto& a : hydration.unit_fixups[i]->async_fns) {
      const auto found = program.structures->find(a.op.env_name);
      Structure* op =
          found == program.structures->end() ? nullptr : found->second;
      if (!op || op->async_fn != a.fn || op->instance_of ||
          op->module_name != a.op.module_name) {
        return false;
      }
      Function* fn_ptr = a.fn;
      fn_ptr->async_op = op;
      undo_steps.emplace_back([fn_ptr]() { fn_ptr->async_op = nullptr; });
    }
  }

  // Nominal layouts & depths for hydrated structures / enumerations.
  for (const auto& [k, lay] : pt.nominal_layouts) {
    if (k.empty() || lay.align == 0) {
      return false;
    }
    if (program.structures->contains(k) || program.enumerations->contains(k)) {
      save_map_write(*program.nominal_layouts, k, lay);
    }
  }
  for (const auto& [k, d] : pt.nominal_depths) {
    if (k.empty()) {
      return false;
    }
    if (program.structures->contains(k) || program.enumerations->contains(k)) {
      save_map_write(*program.nominal_depths, k, static_cast<size_t>(d));
    }
  }
  return true;
}

}  // namespace Agni::snapshot_internal
