#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"

namespace Agni::snapshot_internal {

bool WriteProgramConformanceTables(
    const Program& program, const PtrLookup& ptrs,
    const std::vector<size_t>& valid_unit_indices,
    const PureStdSelection& selection,
    const std::unordered_set<std::string>& owned_nominals,
    const std::unordered_set<const Structure*>& written_envs,
    const std::unordered_set<std::string>& std_async_ops, bool is_pkg_mode,
    bool strict_std_audit, ProgramTablesBlob& pt) {
  const auto& pure_nominals = selection.pure_nominals;
  const auto& instance_deps = selection.instance_deps;

  auto touches_owned = [&](const std::set<std::string>& deps) -> bool {
    if (!is_pkg_mode) {
      return true;
    }
    for (const auto& d : deps) {
      if (ptrs.std_modules.contains(d)) {
        return true;
      }
    }
    return false;
  };

  // `<op>|<Iface>` / `<op>|<Iface>.<Assoc>` written below, for the STRICT audit
  // (review S2).
  std::unordered_set<std::string> op_tables_written;

  // Track which (iface, target[, args_text]) conformances are owned by
  // `shipped_std` via `conformance_homes`, mapping to their defining home
  // module(s) so cross-module stdlib conformances NEVER leak when their home
  // module is not imported!
  std::map<std::tuple<const Interface*, std::string, std::string>, std::string>
      std_homes_exact;
  std::map<std::pair<const Interface*, std::string>, std::set<std::string>>
      std_homes_pair;
  for (const auto& [key, home] : program.m_ConformanceHomes) {
    const auto& [iface, target, args_text] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    const auto mit = ptrs.mod_to_name.find(home);
    if (iit == ptrs.iface_to_ref.end() || mit == ptrs.mod_to_name.end()) {
      continue;
    }
    std::set<std::string> deps{iit->second.module_name, mit->second};
    if (!CollectTargetKeyStdModules(target, ptrs, pure_nominals, instance_deps,
                                    deps) ||
        !CollectArgsTextStdModules(args_text, ptrs, pure_nominals,
                                   instance_deps, deps)) {
      continue;
    }
    std_homes_exact.emplace(std::tuple{iface, target, args_text}, mit->second);
    std_homes_pair[{iface, target}].insert(mit->second);
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteIfaceRef(iface);
    bw.WriteString(target);
    bw.WriteString(args_text);
    aw.WriteModRef(home);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    if (touches_owned(deps)) {
      std::string k = iit->second.module_name;
      k.push_back('#');
      k += std::to_string(iit->second.iface_idx);
      k.push_back('|');
      k += target;
      k.push_back('|');
      k += args_text;
      pt.conformance_homes.push_back(
          {std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
    }
  }

  auto split_target_args = [](const std::string& full_target,
                              std::string& base_target,
                              std::string& args_text) -> bool {
    if (const auto pipe = full_target.find('|'); pipe != std::string::npos) {
      base_target = full_target.substr(0, pipe);
      args_text = full_target.substr(pipe + 1);
      return true;
    }
    base_target = full_target;
    args_text.clear();
    return false;
  };
  auto lookup_conformance_homes =
      [&](const Interface* iface, const std::string& base_target,
          const std::string& args_text, bool has_args,
          bool allow_direct_nominal) -> std::vector<std::string> {
    std::vector<std::string> homes;
    if (has_args) {
      if (const auto it = std_homes_exact.find({iface, base_target, args_text});
          it != std_homes_exact.end()) {
        homes.push_back(it->second);
        return homes;
      }
    }
    if (const auto pit = std_homes_pair.find({iface, base_target});
        pit != std_homes_pair.end() && !pit->second.empty()) {
      homes.assign(pit->second.begin(), pit->second.end());
      return homes;
    }
    if (allow_direct_nominal && (ptrs.nominal_to_mod.contains(base_target) ||
                                 pure_nominals.contains(base_target))) {
      homes.emplace_back();  // empty = owned directly by the nominal's own
                             // module
    }
    return homes;
  };

  for (const auto& [iface, target] : program.m_Conformances) {
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    const auto homes =
        lookup_conformance_homes(iface, base_target, args_text, has_args, true);
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!CollectTargetKeyStdModules(base_target, ptrs, pure_nominals,
                                    instance_deps, base_deps) ||
        !CollectArgsTextStdModules(args_text, ptrs, pure_nominals,
                                   instance_deps, base_deps)) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteIfaceRef(iface);
      bw.WriteString(target);
      // Keep a conformance and its head in one entry. A partial hydration
      // must never restore a conditional implementation without its bounds.
      const auto heads = program.m_ConformanceConditions.find({iface, target});
      std::vector<const Program::ConformanceHeads::value_type*> local_heads;
      if (heads != program.m_ConformanceConditions.end()) {
        for (const auto& head : heads->second) {
          const auto owner = std_homes_exact.find({iface, target, head.first});
          if (owner == std_homes_exact.end()) {
            // Coherence permits a user module to add a specialization
            // for its own operand even when target and interface ship.
            const auto registered =
                program.m_ConformanceHomes.find({iface, target, head.first});
            if (registered != program.m_ConformanceHomes.end() &&
                std::ranges::any_of(program.m_Units, [&](const auto& unit) {
                  return !ptrs.std_modules.contains(unit->m_Module.m_Name) &&
                         &unit->m_Module == registered->second;
                })) {
              continue;
            }
            if (const auto trace =
                    TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
                trace && *trace == "1") {
              std::fprintf(stderr,
                           "[pkg-snap] drop conf head missing owner: %s|%s\n",
                           target.c_str(), head.first.c_str());
            }
            return false;
          }
          if (owner->second == home_mod) {
            local_heads.push_back(&head);
          }
        }
        if (home_mod.empty() && local_heads.empty()) {
          // A direct nominal fallback must not invent an unconditional
          // implementation when the only head belongs to the user.
          continue;
        }
      }
      bw.WriteVarUint(local_heads.size());
      for (const auto* head : local_heads) {
        bw.WriteString(head->first);
        bw.WriteVarUint(head->second.size());
        for (const auto& bounds : head->second) {
          bw.WriteVarUint(bounds.size());
          for (const auto& [bound, arguments] : bounds) {
            aw.WriteIfaceRef(bound);
            bw.WriteVarUint(arguments.size());
            for (const auto& argument : arguments) {
              if (!CollectTypeStdModules(argument, program, ptrs, pure_nominals,
                                         instance_deps, deps)) {
                if (const auto trace =
                        TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
                    trace && *trace == "1") {
                  std::fprintf(stderr, "[pkg-snap] drop conf arg collect: %s\n",
                               target.c_str());
                }
                return false;
              }
              aw.WriteType(argument);
            }
          }
        }
      }
      if (!aw.ok || bw.failed_) {
        if (const auto trace =
                TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
            trace && *trace == "1") {
          std::fprintf(stderr, "[pkg-snap] drop conf aw: %s\n", target.c_str());
        }
        return false;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      if (touches_owned(deps)) {
        pt.conformances.push_back(
            {k, ToSortedVec(deps), bw.FinishWithStrings()});
      }
      if (!has_args && std_async_ops.contains(base_target)) {
        op_tables_written.insert(base_target + "|" + iface->m_Name);
      }
    }
  }

  for (const auto& [key, mp] : program.m_AssociatedTypes) {
    const auto& [iface, target] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    auto homes = lookup_conformance_homes(iface, base_target, args_text,
                                          has_args, false);
    if (homes.empty() && !has_args && std_async_ops.contains(base_target)) {
      // G5.0: an async fn's operation type gets its `Operation.Output` /
      // `Iterator.Item` from the checker (no conformance statement, so no
      // home): owned by the op itself.
      homes.emplace_back();
    }
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!CollectTargetKeyStdModules(base_target, ptrs, pure_nominals,
                                    instance_deps, base_deps) ||
        !CollectArgsTextStdModules(args_text, ptrs, pure_nominals,
                                   instance_deps, base_deps) ||
        !touches_owned(base_deps)) {
      continue;
    }
    bool ok = true;
    for (const auto& [_, t] : mp) {
      if (!CollectTypeStdModules(t, program, ptrs, pure_nominals, instance_deps,
                                 base_deps)) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteIfaceRef(iface);
      bw.WriteString(target);
      bw.WriteVarUint(mp.size());
      for (const auto& [aname, t] : mp) {
        bw.WriteString(aname);
        aw.WriteType(t);
      }
      if (!aw.ok || bw.failed_) {
        continue;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      pt.associated_types.push_back(
          {k, ToSortedVec(deps), bw.FinishWithStrings()});
      if (!has_args && std_async_ops.contains(base_target)) {
        for (const auto& [aname, _] : mp) {
          std::string table_key = base_target;
          table_key += '|';
          table_key += iface->m_Name;
          table_key += '.';
          table_key += aname;
          op_tables_written.insert(std::move(table_key));
        }
      }
    }
  }
  // G5.0 review S2: a std operation type without its conformance or associated
  // type is a warm-build type error waiting to happen; the STRICT audit names
  // every gap.
  if (strict_std_audit) {
    std::vector<std::string> gaps;
    for (const Structure* s : selection.keep_closures) {
      if (!s->m_AsyncFn || !written_envs.contains(s)) {
        continue;
      }
      const std::string name = s->m_Type.m_Name.Str();
      const std::string conformance_key = name + "|Operation";
      const std::string assoc_key = conformance_key + ".Output";
      if (!op_tables_written.contains(conformance_key)) {
        gaps.push_back(name + " (conformance Operation)");
      }
      if (!op_tables_written.contains(assoc_key)) {
        gaps.push_back(name + " (associated type Operation.Output)");
      }
    }
    if (!gaps.empty()) {
      std::sort(gaps.begin(), gaps.end());
      std::string names;
      for (const auto& n : gaps) {
        names += (names.empty() ? "" : ", ") + n;
      }
      std::fprintf(stderr,
                   "internal: std.cxmod drops %zu std async operation table "
                   "entr(ies): %s\n",
                   gaps.size(), names.c_str());
      std::fflush(stderr);
      std::_Exit(70);
    }
  }

  for (const auto& [key, mp] : program.m_AssociatedConsts) {
    const auto& [iface, target] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    const auto homes = lookup_conformance_homes(iface, base_target, args_text,
                                                has_args, false);
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!CollectTargetKeyStdModules(base_target, ptrs, pure_nominals,
                                    instance_deps, base_deps) ||
        !CollectArgsTextStdModules(args_text, ptrs, pure_nominals,
                                   instance_deps, base_deps) ||
        !touches_owned(base_deps)) {
      continue;
    }
    bool ok = true;
    for (const auto& [_, c] : mp) {
      const auto cit = ptrs.const_to_ref.find(c);
      if (cit == ptrs.const_to_ref.end()) {
        ok = false;
        break;
      }
      base_deps.insert(cit->second.module_name);
    }
    if (!ok) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteIfaceRef(iface);
      bw.WriteString(target);
      bw.WriteVarUint(mp.size());
      for (const auto& [cname, c] : mp) {
        bw.WriteString(cname);
        aw.WriteConstRef(c);
      }
      if (!aw.ok || bw.failed_) {
        continue;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      pt.associated_consts.push_back(
          {k, ToSortedVec(deps), bw.FinishWithStrings()});
    }
  }

  for (const auto& [key, val] : program.m_ConformanceMethods) {
    const auto& [iface, target, args_text, req] = key;
    const auto& [fn, home] = val;
    const auto iit = ptrs.iface_to_ref.find(iface);
    const auto fit = ptrs.fn_to_ref.find(fn);
    const auto mit = ptrs.mod_to_name.find(home);
    if (iit == ptrs.iface_to_ref.end() || fit == ptrs.fn_to_ref.end() ||
        mit == ptrs.mod_to_name.end()) {
      continue;
    }
    std::set<std::string> deps{iit->second.module_name, fit->second.module_name,
                               mit->second};
    if (!CollectTargetKeyStdModules(target, ptrs, pure_nominals, instance_deps,
                                    deps) ||
        !CollectArgsTextStdModules(args_text, ptrs, pure_nominals,
                                   instance_deps, deps) ||
        !touches_owned(deps)) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteIfaceRef(iface);
    bw.WriteString(target);
    bw.WriteString(args_text);
    bw.WriteString(req);
    aw.WriteFnRef(fn);
    aw.WriteModRef(home);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    std::string k = iit->second.module_name;
    k.push_back('#');
    k += std::to_string(iit->second.iface_idx);
    k.push_back('|');
    k += target;
    k.push_back('|');
    k += args_text;
    k.push_back('|');
    k += req;
    pt.conformance_methods.push_back(
        {std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
  }

  // Union-merged `Structure::interface_methods` for all module-owned stdlib
  // structures and pure-stdlib instantiated structures/tuples/closures.
  auto emit_struct_iface_methods =
      [&](const Structure& st, const std::set<std::string>& struct_deps) {
        if (!st.m_InterfaceMethods || st.m_Type.m_Name.Empty()) {
          return;
        }
        const std::string struct_name = st.m_Type.m_Name.Str();
        for (const auto& [mname, pair] : *st.m_InterfaceMethods) {
          const auto fit = pair.first ? ptrs.fn_to_ref.find(pair.first)
                                      : ptrs.fn_to_ref.end();
          const auto mit = pair.second ? ptrs.mod_to_name.find(pair.second)
                                       : ptrs.mod_to_name.end();
          if (fit == ptrs.fn_to_ref.end() || mit == ptrs.mod_to_name.end()) {
            continue;
          }
          std::set<std::string> deps = struct_deps;
          deps.insert(fit->second.module_name);
          deps.insert(mit->second);
          BinWriter bw;
          AstWriter aw{bw, ptrs, true, &deps};
          bw.WriteString(struct_name);
          bw.WriteString(mname);
          aw.WriteFnRef(pair.first);
          aw.WriteModRef(pair.second);
          if (!aw.ok || bw.failed_) {
            continue;
          }
          std::string k = struct_name;
          k.push_back('|');
          k += mname;
          k.push_back('|');
          k += mit->second;
          pt.struct_interface_methods.push_back(
              {std::move(k), ToSortedVec(deps), bw.FinishWithStrings()});
        }
      };
  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.m_Units[idx];
    const std::set<std::string> u_deps{u.m_Module.m_Name};
    for (const auto& st : u.m_Module.m_Structures) {
      emit_struct_iface_methods(st, u_deps);
    }
  }
  for (const Structure* s : selection.keep_struct_insts) {
    const auto& deps = instance_deps.at(s->m_Type.m_Name.Str());
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->m_Type.m_Name.Str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }
  for (const Structure* s : selection.keep_tuples) {
    const auto& deps = instance_deps.at(s->m_Type.m_Name.Str());
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->m_Type.m_Name.Str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }
  for (const Structure* s : selection.keep_closures) {
    const auto& deps = instance_deps.at(s->m_Type.m_Name.Str());
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->m_Type.m_Name.Str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }

  if (program.m_NonRootBodyChecks) {
    const auto& checks = *program.m_NonRootBodyChecks;
    for (size_t idx = 0; idx < checks.m_ConstForReqs.size(); ++idx) {
      const auto& req = checks.m_ConstForReqs[idx];
      const auto fit = ptrs.fn_to_ref.find(req.m_Fn);
      if (fit == ptrs.fn_to_ref.end() ||
          !ptrs.std_modules.contains(req.m_SiteModule)) {
        continue;
      }
      std::set<std::string> deps{fit->second.module_name, req.m_SiteModule};
      if (!CollectTypeStdModules(req.m_Target, program, ptrs, pure_nominals,
                                 instance_deps, deps)) {
        continue;
      }
      for (const auto& [_, bi] : req.m_Bound.m_Interfaces) {
        if (const auto bit = ptrs.iface_to_ref.find(bi);
            bit != ptrs.iface_to_ref.end()) {
          deps.insert(bit->second.module_name);
        }
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteFnRef(req.m_Fn);
      aw.WriteType(req.m_Target);
      aw.WriteGenericParam(req.m_Bound);
      bw.WriteSpan(req.m_LoopSpan);
      bw.WriteString(req.m_SiteModule);
      bw.WriteBool(req.m_IsEnum);
      if (!aw.ok || bw.failed_) {
        continue;
      }
      const std::string k =
          fit->second.module_name + ":" + std::to_string(fit->second.kind) +
          ":" + std::to_string(fit->second.fn_idx) + ":" +
          std::to_string(req.m_LoopSpan.m_Start) + ":" + req.m_Bound.m_Name;
      pt.const_for_reqs.push_back(
          {k, ToSortedVec(deps), bw.FinishWithStrings()});
    }
    for (size_t idx = 0; idx < checks.m_GenericEdges.size(); ++idx) {
      const auto& edge = checks.m_GenericEdges[idx];
      const auto caller_it = ptrs.fn_to_ref.find(edge.m_Caller);
      const auto callee_it = ptrs.fn_to_ref.find(edge.m_Callee);
      if (caller_it == ptrs.fn_to_ref.end() ||
          callee_it == ptrs.fn_to_ref.end()) {
        continue;
      }
      std::set<std::string> deps{caller_it->second.module_name,
                                 callee_it->second.module_name};
      bool ok = touches_owned(deps);
      for (const auto& a : edge.m_Args) {
        if (!CollectTypeStdModules(a, program, ptrs, pure_nominals,
                                   instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (!ok) {
        continue;
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteFnRef(edge.m_Caller);
      aw.WriteFnRef(edge.m_Callee);
      bw.WriteVarUint(edge.m_Args.size());
      for (const auto& a : edge.m_Args) {
        aw.WriteType(a);
      }
      if (!aw.ok || bw.failed_) {
        continue;
      }
      const std::string payload = bw.FinishWithStrings();
      Hasher kh;
      kh.Update(payload);
      const std::string k = caller_it->second.module_name + ":" +
                            std::to_string(caller_it->second.kind) + ":" +
                            std::to_string(caller_it->second.fn_idx) + "->" +
                            callee_it->second.module_name + ":" +
                            std::to_string(callee_it->second.kind) + ":" +
                            std::to_string(callee_it->second.fn_idx) + ":" +
                            kh.GetHexDigest();
      pt.generic_edges.push_back({k, ToSortedVec(deps), payload});
    }
    for (size_t idx = 0; idx < checks.m_StaticAssertReqs.size(); ++idx) {
      const auto& req = checks.m_StaticAssertReqs[idx];
      const auto fit = ptrs.fn_to_ref.find(req.m_Fn);
      if (fit == ptrs.fn_to_ref.end() || !req.m_Condition ||
          !ptrs.std_modules.contains(req.m_SiteModule)) {
        continue;
      }
      std::set<std::string> deps{fit->second.module_name, req.m_SiteModule};
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.WriteFnRef(req.m_Fn);
      aw.WriteOptExpr(req.m_Condition);
      bw.WriteString(req.m_Message);
      bw.WriteString(req.m_SiteModule);
      if (!aw.ok || bw.failed_) {
        continue;
      }
      const std::string k =
          fit->second.module_name + ":" + std::to_string(fit->second.kind) +
          ":" + std::to_string(fit->second.fn_idx) + ":" +
          std::to_string(req.m_Condition->m_Span.m_Start) + ":" + req.m_Message;
      pt.static_assert_reqs.push_back(
          {k, ToSortedVec(deps), bw.FinishWithStrings()});
    }
  }
  return true;
}

}  // namespace Agni::snapshot_internal
