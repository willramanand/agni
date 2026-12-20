#include "cache/snapshot/HydrateInternal.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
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
          if (br.failed_ || !bound || n > bound->generics.size()) {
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
    const auto sit = program.structures->find(struct_name);
    if (sit == program.structures->end() || !sit->second) {
      return false;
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
      return false;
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
      return false;
    }
    checks->const_for_reqs.push_back(std::move(req));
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
    edge.caller = resolve_fn(ar.ReadFnRef());
    edge.callee = resolve_fn(ar.ReadFnRef());
    const size_t n = br.Count(kMaxVecItems, 3);
    if (br.failed_ || !edge.caller || !edge.callee) {
      return false;
    }
    edge.args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ar.ReadType(edge.args[i], false);
    }
    if (br.failed_) {
      return false;
    }
    checks->generic_edges.push_back(std::move(edge));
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
    req.fn = resolve_fn(ar.ReadFnRef());
    auto cond = ar.ReadOptExpr();
    req.message = br.ReadString();
    req.site_module = br.ReadString();
    if (br.failed_ || !req.fn || !cond) {
      return false;
    }
    req.owned_condition = to_shared_expr(std::move(cond));
    req.condition = req.owned_condition.get();
    checks->static_assert_reqs.push_back(std::move(req));
  }
  program.non_root_body_checks = std::move(checks);
  return true;
}

bool CheckHydrationCompleteness(HydrateContext& ctx) {
  Program& program = ctx.program;
  auto is_target_unit = [&](size_t idx, const Unit& u) {
    return ctx.is_target_unit(idx, u);
  };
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
            { ctx.abort_why = ("missing_struct_layout_or_depth:" + nm); return false; }
          }
        }
      }
      for (const auto& en : u.module.enumerations) {
        if (!en.poisoned && en.generics.empty() && !en.type.name.empty()) {
          const std::string& nm = en.type.name.str();
          if (!program.nominal_layouts->contains(nm) ||
              !program.nominal_depths->contains(nm)) {
            { ctx.abort_why = ("missing_enum_layout_or_depth:" + nm); return false; }
          }
        }
      }
      for (const auto& fn : u.module.functions) {
        if (fn.async_function && !fn.poisoned) {
          if (!fn.async_op || !fn.async_poll) {
            { ctx.abort_why = "missing_async_wiring"; return false; }
          }
        }
      }
    }
    for (const auto& [key, _] : program.associated_types) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = ("missing_conf_for_assoc_type:" + key.second); return false; }
      }
    }
    for (const auto& [key, _] : program.associated_consts) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = 
            ("missing_conf_for_assoc_const:" + key.second); return false; }
      }
    }
    for (const auto& [key, _] : program.conformance_conditions) {
      if (!has_conf(key.first, key.second)) {
        { ctx.abort_why = ("missing_conf_for_cond:" + key.second); return false; }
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
        { ctx.abort_why = msg; return false; }
      }
    }
  return true;
}

}  // namespace Agni::snapshot_internal
