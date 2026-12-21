#include "cache/snapshot/HydrateInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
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
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (!program.m_Units[i]->m_SnapshotHydrated ||
        !is_target_unit(i, *program.m_Units[i])) {
      continue;
    }
    for (auto& a : hydration.unit_fixups[i]->async_fns) {
      Function* fn_ptr = a.fn;
      if (!AttachStdAsyncPoll(program, a)) {
        return false;
      }
      undo_steps.emplace_back([fn_ptr]() { fn_ptr->m_AsyncPoll = nullptr; });
    }
  }

  // 2. Apply all per-unit pointer fixups and populate base
  // structures/enumerations/sealed/const.
  if (!program.m_Structures) {
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
  }
  if (!program.m_Enumerations) {
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  }
  if (!program.m_NominalLayouts) {
    program.m_NominalLayouts =
        std::make_unique<StringUnorderedMap<StorageLayout>>();
  }
  if (!program.m_NominalDepths) {
    program.m_NominalDepths = std::make_unique<StringUnorderedMap<size_t>>();
  }

  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (!program.m_Units[i]->m_SnapshotHydrated ||
        !is_target_unit(i, *program.m_Units[i])) {
      continue;
    }
    auto& u = *program.m_Units[i];
    const auto& fx = *hydration.unit_fixups[i];

    for (auto& g : u.m_Module.m_Globals) {
      if (g.m_IsStatic) {
        g.m_Unit = i;
      }
    }
    for (const auto& mod_name : fx.implicit_import_modules) {
      if (Unit* im = resolve_unit({mod_name})) {
        u.m_ImplicitImportUses.push_back(&im->m_Module);
      } else {
        return false;
      }
    }
    for (const auto& f : fx.struct_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.m_Module.m_Structures.size()) {
        return false;
      }
      u.m_Module.m_Structures[f.struct_idx].m_Destructor = fn;
    }
    for (const auto& f : fx.struct_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.struct_idx >= u.m_Module.m_Structures.size()) {
        return false;
      }
      u.m_Module.m_Structures[f.struct_idx].m_GenericUnit = gu;
    }
    for (const auto& f : fx.struct_closures) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.struct_idx >= u.m_Module.m_Structures.size()) {
        return false;
      }
      u.m_Module.m_Structures[f.struct_idx].m_Closure = fn;
    }
    for (const auto& f : fx.enum_destructors) {
      Function* fn = resolve_fn(f.fn);
      if (!fn || f.enum_idx >= u.m_Module.m_Enumerations.size()) {
        return false;
      }
      u.m_Module.m_Enumerations[f.enum_idx].m_Destructor = fn;
    }
    for (const auto& f : fx.enum_generic_units) {
      Unit* gu = resolve_unit(f.unit);
      if (!gu || f.enum_idx >= u.m_Module.m_Enumerations.size()) {
        return false;
      }
      u.m_Module.m_Enumerations[f.enum_idx].m_GenericUnit = gu;
    }
    for (const auto& f : fx.generic_param_ifaces) {
      f.param->m_Interfaces.clear();
      f.param->m_Interfaces.reserve(f.ifaces.size());
      for (const auto& ref : f.ifaces) {
        const auto resolved = resolve_iface(ref);
        if (!resolved.second) {
          return false;
        }
        f.param->m_Interfaces.push_back(resolved);
      }
    }
    for (const auto& f : fx.value_requirements) {
      auto& site = *f.requirement;
      site.m_Unit = resolve_unit(f.unit);
      if (!site.m_Unit || site.m_Span.m_Start >= site.m_Span.m_End ||
          site.m_Span.m_End > site.m_Unit->m_Source->m_Text.size()) {
        return false;
      }
    }
    for (const auto& f : fx.result_members) {
      const auto* target = resolve_fn(f.target);
      if (!target || f.member->m_Parameter >= target->m_Generics.size()) {
        return false;
      }
      f.member->m_Target = target;
    }
    for (const auto& f : fx.fn_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.fn->m_BoundInterface = resolve_iface(f.bound_iface).second;
        if (!f.fn->m_BoundInterface) {
          return false;
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.fn->m_DynInterface = resolve_iface(f.dyn_iface).second;
        if (!f.fn->m_DynInterface) {
          return false;
        }
      }
      if (f.default_template.kind != 0) {
        f.fn->m_DefaultTemplate = resolve_fn(f.default_template);
        if (!f.fn->m_DefaultTemplate) {
          return false;
        }
      }
    }
    for (const auto& f : fx.expr_ptrs) {
      if (!f.bound_iface.module_name.empty()) {
        f.expr->m_BoundInterface = resolve_iface(f.bound_iface).second;
        if (!f.expr->m_BoundInterface) {
          return false;
        }
      }
      if (!f.dyn_iface.module_name.empty()) {
        f.expr->m_DynInterface = resolve_iface(f.dyn_iface).second;
        if (!f.expr->m_DynInterface) {
          return false;
        }
      }
      if (f.instance_call) {
        Function* g = resolve_fn(f.instance_call->first);
        if (!g) {
          return false;
        }
        auto ic = std::make_shared<InstanceCall>();
        ic->m_Generic = g;
        ic->m_Args = f.instance_call->second;
        f.expr->m_InstanceCall = std::move(ic);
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
            ic->m_Generic = g;
            ic->m_Args = f.dyn_slot_calls[k]->second;
            (*vec)[k] = std::move(ic);
          }
        }
        f.expr->m_DynSlotCalls = std::move(vec);
      }
    }

    // Register unit's declared structures, enumerations, sealed methods,
    // const_functions.
    for (auto& st : u.m_Module.m_Structures) {
      if (!st.m_Poisoned && !st.m_Type.m_Name.Empty()) {
        save_map_write(*program.m_Structures, st.m_Type.m_Name, &st);
      }
    }
    for (auto& en : u.m_Module.m_Enumerations) {
      if (!en.m_Poisoned && !en.m_Type.m_Name.Empty()) {
        save_map_write(*program.m_Enumerations, en.m_Type.m_Name, &en);
      }
    }
    for (auto& fn : u.m_Module.m_Functions) {
      if (fn.m_ConstFn && !fn.m_Poisoned) {
        save_map_write(program.m_ConstFunctions, fn.m_LinkName, &fn);
      }
      if (fn.m_SealedBuiltin && !fn.m_Poisoned) {
        const auto dot = fn.m_Name.rfind('.');
        if (dot != std::string::npos) {
          std::string method = fn.m_Name.substr(dot + 1);
          auto& bucket = program.m_SealedMethods[method];
          if (std::ranges::find(bucket, &fn) == bucket.end()) {
            const size_t prev_sz = bucket.size();
            bucket.push_back(&fn);
            undo_steps.emplace_back(
                [&program, method = std::move(method), prev_sz]() {
                  if (prev_sz == 0) {
                    program.m_SealedMethods.erase(method);
                  } else if (auto it = program.m_SealedMethods.find(method);
                             it != program.m_SealedMethods.end()) {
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
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (program.m_Units[i]->m_SnapshotHydrated &&
        is_target_unit(i, *program.m_Units[i])) {
      fallback_std_unit = program.m_Units[i].get();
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
      if (program.m_Structures->contains(made->m_Type.m_Name)) {
        continue;
      }
      if (count_name_bytes) {
        program.m_InstanceNameBytes += made->m_Type.m_Name.Str().size();
      }
      save_map_write(*program.m_Structures, made->m_Type.m_Name, made.get());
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
          !live_by_mod.contains(made->m_ModuleName)) {
        made->m_ModuleName = fallback_std_unit->m_Module.m_Name;
      }
      const auto& ekey = key_by_name ? TypeName(made->m_Name) : made->m_Type.m_Name;
      if (program.m_Enumerations->contains(ekey)) {
        continue;
      }
      if (count_name_bytes) {
        program.m_InstanceNameBytes += made->m_Type.m_Name.Str().size();
      }
      save_map_write(*program.m_Enumerations, ekey, made.get());
      dst.push_back(std::move(made));
    }
    return true;
  };

  // Closure envs first: a generic closure's env instance resolves its template
  // by name.
  if (!decode_struct_list(pt.closure_environments, program.m_ClosureEnvironments,
                          false) ||
      !decode_struct_list(pt.struct_instances, program.m_StructureInstances,
                          true) ||
      !decode_enum_list(pt.enum_instances, program.m_EnumerationInstances, true,
                        false) ||
      !decode_struct_list(pt.tuple_structures, program.m_TupleStructures, true,
                          true) ||
      !decode_enum_list(pt.result_shapes, program.m_ResultShapes, false, true)) {
    return false;
  }
  // G5.0: link each hydrated async fn to its operation type (decoded just above
  // as a `closure_environments` entry whose `async_fn` already names that fn).
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (!program.m_Units[i]->m_SnapshotHydrated ||
        !is_target_unit(i, *program.m_Units[i])) {
      continue;
    }
    for (const auto& a : hydration.unit_fixups[i]->async_fns) {
      const auto found = program.m_Structures->find(a.op.env_name);
      Structure* op =
          found == program.m_Structures->end() ? nullptr : found->second;
      if (!op || op->m_AsyncFn != a.fn || op->m_InstanceOf ||
          op->m_ModuleName != a.op.module_name) {
        return false;
      }
      Function* fn_ptr = a.fn;
      fn_ptr->m_AsyncOp = op;
      undo_steps.emplace_back([fn_ptr]() { fn_ptr->m_AsyncOp = nullptr; });
    }
  }

  // Nominal layouts & depths for hydrated structures / enumerations.
  for (const auto& [k, lay] : pt.nominal_layouts) {
    if (k.empty() || lay.m_Align == 0) {
      return false;
    }
    if (program.m_Structures->contains(k) || program.m_Enumerations->contains(k)) {
      save_map_write(*program.m_NominalLayouts, k, lay);
    }
  }
  for (const auto& [k, d] : pt.nominal_depths) {
    if (k.empty()) {
      return false;
    }
    if (program.m_Structures->contains(k) || program.m_Enumerations->contains(k)) {
      save_map_write(*program.m_NominalDepths, k, static_cast<size_t>(d));
    }
  }
  return true;
}

}  // namespace Agni::snapshot_internal
