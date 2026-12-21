#include "cache/snapshot/HydrateInternal.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Arena.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

bool HydrateConformanceAndChecks(HydrateContext& ctx,
                                 const ProgramTablesBlob& pt) {
  Program& program = ctx.program;
  auto& live_by_mod = ctx.live_by_mod;
  auto& undo_steps = ctx.undo_steps;
  auto resolve_unit = [&](const SnapUnitRef& ref) {
    return ctx.resolve_unit(ref);
  };
  auto resolve_iface = [&](const SnapIfaceRef& ref) {
    return ctx.resolve_iface(ref);
  };
  auto resolve_fn = [&](const SnapFnRef& ref) {
    return ctx.resolve_fn(ref);
  };
  auto resolve_const = [&](const SnapConstRef& ref) {
    return ctx.resolve_const(ref);
  };
  // Conformances
  for (const auto& entry : pt.conformances) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t head_count = br.Count(kMaxVecItems, 2);
    if (br.failed_ || !iface) {
      return false;
    }
    Program::ConformanceHeads heads;
    for (size_t h = 0; h < head_count; ++h) {
      const auto specialization = br.ReadString();
      const size_t pn = br.Count(kMaxVecItems, 1);
      if (br.failed_ || !pn || heads.contains(specialization)) {
        return false;
      }
      auto& conditions = heads[specialization];
      conditions.resize(pn);
      for (auto& bounds : conditions) {
        const size_t bn = br.Count(kMaxVecItems, 2);
        if (br.failed_) {
          return false;
        }
        bounds.resize(bn);
        for (auto& [bound, arguments] : bounds) {
          bound = resolve_iface(ar.ReadIfaceRef()).second;
          const size_t n = br.Count(kMaxVecItems, 4);
          if (br.failed_ || !bound || n > bound->m_Generics.size()) {
            return false;
          }
          arguments.resize(n);
          for (auto& argument : arguments) {
            ar.ReadType(argument, false);
            if (br.failed_) {
              return false;
            }
          }
        }
      }
    }
    if (br.Remaining() != 0) {
      return false;
    }
    if (program.m_Conformances.emplace(iface, target).second) {
      undo_steps.emplace_back([&program, iface, t = target]() {
        program.m_Conformances.erase({iface, t});
      });
    }
    if (!heads.empty()) {
      auto ckey = std::pair{iface, target};
      const auto cit = program.m_ConformanceConditions.find(ckey);
      if (cit == program.m_ConformanceConditions.end()) {
        undo_steps.emplace_back(
            [&program, ckey]() { program.m_ConformanceConditions.erase(ckey); });
      } else {
        auto prev_heads =
            std::make_shared<Program::ConformanceHeads>(cit->second);
        undo_steps.emplace_back(
            [&program, ckey, prev_heads = std::move(prev_heads)]() mutable {
              program.m_ConformanceConditions[ckey] = std::move(*prev_heads);
            });
      }
      program.m_ConformanceConditions[ckey].merge(heads);
      if (!heads.empty()) {
        return false;
      }
    }
  }
  for (const auto& entry : pt.associated_types) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t n = br.Count(kMaxVecItems, 4);
    if (br.failed_ || !iface) {
      return false;
    }
    auto akey = std::pair{iface, target};
    const auto ait = program.m_AssociatedTypes.find(akey);
    if (ait == program.m_AssociatedTypes.end()) {
      undo_steps.emplace_back(
          [&program, akey]() { program.m_AssociatedTypes.erase(akey); });
    } else {
      auto prev_mp =
          std::make_shared<std::decay_t<decltype(ait->second)>>(ait->second);
      undo_steps.emplace_back(
          [&program, akey, prev_mp = std::move(prev_mp)]() mutable {
            program.m_AssociatedTypes[akey] = std::move(*prev_mp);
          });
    }
    auto& mp = program.m_AssociatedTypes[akey];
    for (size_t i = 0; i < n; ++i) {
      std::string aname = br.ReadString();
      Type t;
      ar.ReadType(t, false);
      if (br.failed_) {
        return false;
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
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const size_t n = br.Count(kMaxVecItems, 2);
    if (br.failed_ || !iface) {
      return false;
    }
    auto ackey = std::pair{iface, target};
    const auto acit = program.m_AssociatedConsts.find(ackey);
    if (acit == program.m_AssociatedConsts.end()) {
      undo_steps.emplace_back(
          [&program, ackey]() { program.m_AssociatedConsts.erase(ackey); });
    } else {
      auto prev_mp =
          std::make_shared<std::decay_t<decltype(acit->second)>>(acit->second);
      undo_steps.emplace_back(
          [&program, ackey, prev_mp = std::move(prev_mp)]() mutable {
            program.m_AssociatedConsts[ackey] = std::move(*prev_mp);
          });
    }
    auto& mp = program.m_AssociatedConsts[ackey];
    for (size_t i = 0; i < n; ++i) {
      std::string cname = br.ReadString();
      const Constant* c = resolve_const(ar.ReadConstRef());
      if (br.failed_ || !c) {
        return false;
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
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const std::string args_text = br.ReadString();
    const std::string req = br.ReadString();
    Function* fn = resolve_fn(ar.ReadFnRef());
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !iface || !fn || !home) {
      return false;
    }
    auto mkey = std::tuple{iface, target, args_text, req};
    if (program.m_ConformanceMethods.emplace(mkey, std::pair{fn, &home->m_Module})
            .second) {
      undo_steps.emplace_back([&program, mkey = std::move(mkey)]() {
        program.m_ConformanceMethods.erase(mkey);
      });
    }
  }
  for (const auto& entry : pt.conformance_homes) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const auto iface = resolve_iface(ar.ReadIfaceRef()).second;
    const std::string target = br.ReadString();
    const std::string args_text = br.ReadString();
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !iface || !home) {
      return false;
    }
    auto hkey = std::tuple{iface, target, args_text};
    if (program.m_ConformanceHomes.emplace(hkey, &home->m_Module).second) {
      undo_steps.emplace_back([&program, hkey = std::move(hkey)]() {
        program.m_ConformanceHomes.erase(hkey);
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
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    const std::string struct_name = br.ReadString();
    std::string method_name = br.ReadString();
    Function* fn = resolve_fn(ar.ReadFnRef());
    Unit* home = resolve_unit(ar.ReadUnitRef());
    if (br.failed_ || !fn || !home) {
      return false;
    }
    const auto sit = program.m_Structures->find(struct_name);
    if (sit == program.m_Structures->end() || !sit->second) {
      return false;
    }
    auto& st = *sit->second;
    const bool had_map = (st.m_InterfaceMethods != nullptr);
    if (!had_map) {
      st.m_InterfaceMethods = std::make_unique<
          std::map<std::string, std::pair<Function*, const Module*>>>();
    }
    auto mit = st.m_InterfaceMethods->find(method_name);
    if (mit == st.m_InterfaceMethods->end()) {
      undo_steps.emplace_back([st_ptr = &st, had_map, method_name]() {
        if (!had_map) {
          st_ptr->m_InterfaceMethods.reset();
        } else if (st_ptr->m_InterfaceMethods) {
          st_ptr->m_InterfaceMethods->erase(method_name);
        }
      });
      st.m_InterfaceMethods->emplace(std::move(method_name),
                                    std::pair{fn, &home->m_Module});
    } else {
      auto prev_pair = mit->second;
      undo_steps.emplace_back([st_ptr = &st, method_name, prev_pair]() {
        if (st_ptr->m_InterfaceMethods) {
          (*st_ptr->m_InterfaceMethods)[method_name] = prev_pair;
        }
      });
      mit->second = {fn, &home->m_Module};
    }
  }

  // Non-root body checks (`const for`, generic call edges, deferred
  // `static_assert`).
  auto checks = program.m_NonRootBodyChecks
                    ? program.m_NonRootBodyChecks
                    : std::make_shared<ProgramBodyChecks>();
  for (const auto& entry : pt.const_for_reqs) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramConstForReq req;
    req.m_Fn = resolve_fn(ar.ReadFnRef());
    ar.ReadType(req.m_Target, false);
    ar.ReadGenericParam(req.m_Bound);
    req.m_LoopSpan = br.ReadSpan();
    req.m_SiteModule = br.ReadString();
    req.m_IsEnum = br.ReadBool();
    if (br.failed_ || !req.m_Fn) {
      return false;
    }
    checks->m_ConstForReqs.push_back(std::move(req));
  }
  for (const auto& entry : pt.generic_edges) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramGenericCallEdge edge;
    edge.m_Caller = resolve_fn(ar.ReadFnRef());
    edge.m_Callee = resolve_fn(ar.ReadFnRef());
    const size_t n = br.Count(kMaxVecItems, 3);
    if (br.failed_ || !edge.m_Caller || !edge.m_Callee) {
      return false;
    }
    edge.m_Args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ar.ReadType(edge.m_Args[i], false);
    }
    if (br.failed_) {
      return false;
    }
    checks->m_GenericEdges.push_back(std::move(edge));
  }
  for (const auto& entry : pt.static_assert_reqs) {
    if (!AllReqsLive(entry.req_modules, live_by_mod)) {
      continue;
    }
    BinReader br(entry.payload.data(), entry.payload.size());
    if (!br.ReadStringTable()) {
      return false;
    }
    AstReader ar{br, nullptr, &live_by_mod, &program};
    ProgramStaticAssertReq req;
    req.m_Fn = resolve_fn(ar.ReadFnRef());
    auto cond = ar.ReadOptExpr();
    req.m_Message = br.ReadString();
    req.m_SiteModule = br.ReadString();
    if (br.failed_ || !req.m_Fn || !cond) {
      return false;
    }
    req.m_OwnedCondition = ToSharedExpr(std::move(cond));
    req.m_Condition = req.m_OwnedCondition.get();
    checks->m_StaticAssertReqs.push_back(std::move(req));
  }
  program.m_NonRootBodyChecks = std::move(checks);
  return true;
}

bool CheckHydrationCompleteness(HydrateContext& ctx) {
  Program& program = ctx.program;
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return ctx.is_target_unit(idx, u);
  };
    auto has_conf = [&](const Interface* iface,
                        const std::string& tgt) -> bool {
      if (program.m_Conformances.contains({iface, tgt})) {
        return true;
      }
      if (const auto pipe = tgt.find('|'); pipe != std::string::npos) {
        return program.m_Conformances.contains({iface, tgt.substr(0, pipe)});
      }
      return false;
    };
    for (size_t i = 0; i < program.m_Units.size(); ++i) {
      const auto& u = *program.m_Units[i];
      if (!u.m_SnapshotHydrated || !is_target_unit(i, u)) {
        continue;
      }
      for (const auto& st : u.m_Module.m_Structures) {
        if (!st.m_Poisoned && st.m_Generics.empty() && !st.m_Type.m_Name.Empty()) {
          const std::string& nm = st.m_Type.m_Name.Str();
          if (!program.m_NominalLayouts->contains(nm) ||
              !program.m_NominalDepths->contains(nm)) {
            { ctx.abort_why = ("missing_struct_layout_or_depth:" + nm); return false; }
          }
        }
      }
      for (const auto& en : u.m_Module.m_Enumerations) {
        if (!en.m_Poisoned && en.m_Generics.empty() && !en.m_Type.m_Name.Empty()) {
          const std::string& nm = en.m_Type.m_Name.Str();
          if (!program.m_NominalLayouts->contains(nm) ||
              !program.m_NominalDepths->contains(nm)) {
            { ctx.abort_why = ("missing_enum_layout_or_depth:" + nm); return false; }
          }
        }
      }
      for (const auto& fn : u.m_Module.m_Functions) {
        if (fn.m_AsyncFunction && !fn.m_Poisoned) {
          if (!fn.m_AsyncOp || !fn.m_AsyncPoll) {
            { ctx.abort_why = "missing_async_wiring"; return false; }
          }
        }
      }
    }
    for (const auto& [key, _] : program.m_AssociatedTypes) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = ("missing_conf_for_assoc_type:" + key.second); return false; }
      }
    }
    for (const auto& [key, _] : program.m_AssociatedConsts) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = 
            ("missing_conf_for_assoc_const:" + key.second); return false; }
      }
    }
    for (const auto& [key, _] : program.m_ConformanceConditions) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = ("missing_conf_for_cond:" + key.second); return false; }
      }
    }
    for (const auto& [key, _] : program.m_ConformanceHomes) {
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
        { ctx.abort_why = msg; return false; }
      }
    }
  return true;
}

}  // namespace Agni::snapshot_internal
