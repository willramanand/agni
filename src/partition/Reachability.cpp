#include "partition/Reachability.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "partition/ReachWalk.hpp"
#include "platform/Environment.hpp"
#include "source/Span.hpp"
#include "typed_walk.hpp"

namespace Agni {

using reach_internal::CollectConcreteNominalsImpl;
using reach_internal::ForEachDynConformanceMethod;
using typed_walk::walk_reach_expr_impl;
using typed_walk::walk_reach_stmt_impl;

bool ReachabilityEnabled(const ReachabilityOptions& opts) {
  if (opts.disabled) {
    return false;
  }
  const auto raw = TryEnvironmentValue("AGNI_INTERNAL_REACHABILITY");
  return !raw || !*raw || **raw != "off";
}
std::expected<Reachability, ReachabilityError> ComputeReachability(
    const Program& program, Partition& partition,
    const ReachabilityOptions& opts, const ReachabilityExpander& expander,
    const ReachabilityReplay& replay) {
  Reachability reach;
  if (!ReachabilityEnabled(opts)) {
    reach.pruned = false;
    return reach;
  }
  reach.pruned = true;
  if (program.m_Units.empty()) {
    return reach;
  }
  std::optional<ReachabilityError> fatal_error;

  std::unordered_map<const Function*, size_t> fn_unit;
  size_t est_fns = 0;
  for (const auto& u : program.m_Units) {
    est_fns +=
        u->m_Module.m_Functions.size() + u->m_Module.m_SynthesizedMethods.size();
  }
  fn_unit.reserve(est_fns);
  reach.reachable_functions.reserve(est_fns);
  std::vector<std::unordered_map<std::string_view, const Function*>>
      unit_extern_fns(program.m_Units.size());
  std::vector<std::unordered_map<std::string_view, const GlobalDeclaration*>>
      unit_extern_globals(program.m_Units.size());
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    for (const auto& f : program.m_Units[u]->m_Module.m_Functions) {
      fn_unit.emplace(&f, u);
      if (f.m_CAbi == Function::CAbi::Extern && !f.m_LinkName.empty()) {
        unit_extern_fns[u].emplace(f.m_LinkName, &f);
      }
      if (f.m_AsyncPoll) {
        fn_unit.emplace(f.m_AsyncPoll, u);
      }
    }
    for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods) {
      fn_unit.emplace(fp.get(), u);
      if (fp->m_AsyncPoll) {
        fn_unit.emplace(fp->m_AsyncPoll, u);
      }
    }
    for (const auto& g : program.m_Units[u]->m_Module.m_Globals) {
      if (g.m_CExtern) {
        const std::string_view sym = g.m_LinkName.empty()
                                         ? std::string_view(g.m_Name)
                                         : std::string_view(g.m_LinkName);
        if (!sym.empty()) {
          unit_extern_globals[u].emplace(sym, &g);
        }
      }
    }
  }
  auto require_fn_unit = [&](const Function* f) -> std::optional<size_t> {
    const auto it = fn_unit.find(f);
    if (it == fn_unit.end()) {
      if (!fatal_error) {
        fatal_error = ReachabilityError{
            ReachabilityError::Kind::kInternalError,
            "internal compiler error: missing declaring unit for reachable "
            "function '" +
                f->m_LinkName + "'"};
      }
      return std::nullopt;
    }
    return it->second;
  };

  struct InstReq {
    std::shared_ptr<const InstanceCall> call;
    Span span;
    size_t span_unit;
  };

  std::vector<const Function*> fn_worklist;
  fn_worklist.reserve(std::min<size_t>(est_fns, 1024));
  std::vector<InstReq> inst_worklist;
  std::vector<std::string_view> nominal_worklist;
  nominal_worklist.reserve(256);
  std::unordered_set<const Constant*> seen_constants;
  std::unordered_set<std::string_view> seen_nominals;
  seen_nominals.reserve(256);
  std::unordered_set<std::string> seen_inst_keys;

  // For summary-eligible non-root units (dependencies/stdlib in per-unit
  // non-library builds): prune completely dead units (0 CGUs), but once a unit
  // is live, retain all its non-generic functions and statics stably so caller
  // edits never churn CGU keys, reshuffle LPT buckets, or trigger SummaryStale.
  const bool summary_eligible_units =
      !opts.whole_program && !opts.library && opts.fuzz_target.empty();
  std::vector<uint8_t> unit_expanded(program.m_Units.size(), 0);
  std::vector<uint8_t> replayed_unit_insts(program.m_Units.size(), 0);
  std::function<void(size_t)> mark_unit_live_if_summary_eligible;

  std::function<void(const Type&)> mark_type;
  auto mark_fn = [&](const Function* f) {
    if (!f || f->m_Builtin || !f->m_Generics.empty() || f->m_Instance) {
      return;
    }
    if (f->m_CAbi == Function::CAbi::Extern) {
      if (reach.reachable_extern_functions.insert(f).second) {
        mark_type(f->m_Result);
        for (const auto& p : f->m_Parameters) {
          mark_type(p.m_Type);
        }
      }
      return;
    }
    const auto u = require_fn_unit(f);
    if (!u) {
      return;
    }
    if (reach.reachable_functions.insert(f).second) {
      fn_worklist.push_back(f);
      mark_unit_live_if_summary_eligible(*u);
    }
  };

  auto mark_nominal_name = [&](std::string_view name) {
    if (!name.empty() && name != "void" && seen_nominals.insert(name).second) {
      nominal_worklist.push_back(name);
    }
  };

  mark_type = [&](const Type& root_type) {
    CollectConcreteNominalsImpl(root_type, mark_nominal_name);
  };

  auto queue_instance = [&](const std::shared_ptr<const InstanceCall>& call,
                            Span span, size_t span_unit) {
    if (!call || !call->m_Generic || call->m_Generic->m_Builtin) {
      return;
    }
    for (const auto& arg : call->m_Args) {
      if (TypeMentionsAnyParameter(arg)) {
        return;
      }
    }
    const std::string link =
        InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
    if (seen_inst_keys.insert(link).second) {
      inst_worklist.push_back({call, span, span_unit});
    }
  };

  size_t active_unit = 0;
  std::function<void(const Expr&)> walk_expr_node;
  std::function<void(const Constant*)> mark_constant = [&](const Constant* c) {
    if (!c || !seen_constants.insert(c).second) {
      return;
    }
    mark_type(c->m_Type);
    if (c->m_Expr) {
      walk_reach_expr_impl(
          *c->m_Expr, walk_expr_node,
          [&](const Stmt& st) {
            walk_reach_stmt_impl(st, walk_expr_node, mark_type);
          },
          mark_type);
    }
  };

  std::function<void(const GlobalDeclaration*)> mark_static =
      [&](const GlobalDeclaration* g) {
        if (!g || !g->m_IsStatic) {
          return;
        }
        if (reach.reachable_statics.insert(g).second) {
          mark_type(g->m_Type);
          if (g->m_Initializer) {
            const size_t saved_unit = active_unit;
            active_unit = g->m_Unit;
            walk_reach_expr_impl(
                *g->m_Initializer, walk_expr_node,
                [&](const Stmt& st) {
                  walk_reach_stmt_impl(st, walk_expr_node, mark_type);
                },
                mark_type);
            active_unit = saved_unit;
          }
          mark_unit_live_if_summary_eligible(g->m_Unit);
        }
      };

  mark_unit_live_if_summary_eligible = [&](size_t u) {
    if (!summary_eligible_units || u == 0 || u >= program.m_Units.size() ||
        unit_expanded[u]) {
      return;
    }
    unit_expanded[u] = true;
    const auto& mod = program.m_Units[u]->m_Module;
    for (const auto& uf : mod.m_Functions) {
      if (uf.m_CAbi != Function::CAbi::Extern && uf.m_Generics.empty() &&
          !uf.m_Test && !uf.m_Bench) {
        mark_fn(&uf);
      }
    }
    for (const auto& ufp : mod.m_SynthesizedMethods) {
      if (ufp->m_Generics.empty()) {
        mark_fn(ufp.get());
      }
    }
    for (const auto& ug : mod.m_Globals) {
      if (ug.m_IsStatic) {
        mark_static(&ug);
      }
    }
  };

  auto mark_link_name = [&](std::string_view link) {
    if (link.empty()) {
      return;
    }
    if (active_unit < unit_extern_fns.size()) {
      if (const auto ufit = unit_extern_fns[active_unit].find(link);
          ufit != unit_extern_fns[active_unit].end()) {
        mark_fn(ufit->second);
        return;
      }
    }
    if (const auto fit = partition.functions.find(link);
        fit != partition.functions.end()) {
      mark_fn(fit->second);
      return;
    }
    if (const auto sit = partition.statics.find(link);
        sit != partition.statics.end()) {
      mark_static(sit->second);
      return;
    }
    if (const auto cit = partition.constants.find(link);
        cit != partition.constants.end()) {
      mark_constant(cit->second);
      return;
    }
    if (active_unit < unit_extern_globals.size()) {
      if (const auto ugit = unit_extern_globals[active_unit].find(link);
          ugit != unit_extern_globals[active_unit].end()) {
        const GlobalDeclaration* g = ugit->second;
        if (reach.reachable_extern_globals.insert(g).second) {
          mark_type(g->m_Type);
        }
        return;
      }
    }
    if (const auto git = partition.foreign_globals.find(link);
        git != partition.foreign_globals.end()) {
      const GlobalDeclaration* g = git->second;
      if (reach.reachable_extern_globals.insert(g).second) {
        mark_type(g->m_Type);
      }
      return;
    }
  };

  walk_expr_node = [&](const Expr& e) {
    if (e.m_InstanceCall && !e.m_InstanceCall->m_Generic->m_Builtin) {
      queue_instance(e.m_InstanceCall, e.m_Span, active_unit);
    }
    if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast) {
      mark_link_name(e.m_LinkName);
    }
    if (e.m_Kind == Expr::Kind::Cast &&
        (e.m_DynInterface || e.m_Type.InterfaceReference() ||
         e.m_Type.OwnedClosure())) {
      for (const auto& slot : e.m_FieldNames) {
        mark_link_name(slot);
      }
      if (e.m_DynSlotCalls) {
        for (const auto& call : *e.m_DynSlotCalls) {
          if (call) {
            queue_instance(call, e.m_Span, active_unit);
          }
        }
      }
      ForEachDynConformanceMethod(program, e,
                                  [&](const Function* m) { mark_fn(m); });
    }
  };

  auto walk_function_body = [&](const Function& f, size_t unit_idx) {
    active_unit = unit_idx;
    mark_type(f.m_Result);
    for (const auto& p : f.m_Parameters) {
      mark_type(p.m_Type);
    }
    if (f.m_AsyncOp) {
      mark_type(f.m_AsyncOp->m_Type);
    }
    if (f.m_AsyncPoll) {
      mark_fn(f.m_AsyncPoll);
    }
    if (f.m_AsyncBody) {
      mark_fn(f.m_AsyncBody);
    }
    if (f.m_SummarySkipped) {
      const auto* outgoing = replay.Outgoing(unit_idx, f);
      if (!outgoing) {
        if (!fatal_error) {
          fatal_error =
              ReachabilityError{ReachabilityError::Kind::kSummaryStale, {}};
        }
        return;
      }
      for (const auto& c : outgoing->callees) {
        mark_link_name(c);
      }
      for (const auto& t : outgoing->nominal_types) {
        mark_nominal_name(t);
      }
      auto queue_calls = [&](std::span<const ReachabilityReplay::Call> calls) {
        for (const auto& call : calls) {
          if (call && call->m_Generic && !call->m_Generic->m_Builtin) {
            queue_instance(call, call->m_Generic->m_Span, unit_idx);
          }
        }
      };
      queue_calls(replay.FunctionCalls(f));
      if (!replayed_unit_insts[unit_idx] && unit_idx < replay.by_unit.size()) {
        replayed_unit_insts[unit_idx] = 1;
        queue_calls(replay.by_unit[unit_idx]);
      }
      return;
    }
    if (f.m_Body) {
      walk_reach_stmt_impl(*f.m_Body, walk_expr_node, mark_type);
    }
  };

  // --- Seed Roots ---
  const auto& root_pkg = program.m_Units[0]->m_PackageId;
  if (opts.is_exec && !opts.test_build && !opts.bench_build &&
      opts.fuzz_target.empty()) {
    for (const auto& f : program.m_Units[0]->m_Module.m_Functions) {
      if (f.m_Name == "main") {
        mark_fn(&f);
      }
    }
  }
  if (!opts.fuzz_target.empty()) {
    if (const auto found = partition.functions.find(opts.fuzz_target);
        found != partition.functions.end()) {
      mark_fn(found->second);
    } else {
      for (const auto& f : program.m_Units[0]->m_Module.m_Functions) {
        if (f.m_Name == opts.fuzz_target || f.m_LinkName == opts.fuzz_target) {
          mark_fn(&f);
        }
      }
    }
  }
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    const auto& unit = *program.m_Units[u];
    const bool root_user_unit =
        !unit.m_ShippedStd && unit.m_PackageId == root_pkg;
    for (const auto& f : unit.m_Module.m_Functions) {
      if (f.m_CAbi == Function::CAbi::Export || f.m_PanicHook ||
          (root_user_unit && ((opts.test_build && (f.m_Test || f.m_Bench)) ||
                              (opts.bench_build && f.m_Bench)))) {
        mark_fn(&f);
      }
    }
  }

  // --- Fixpoint Worklist ---
  size_t walked_instances = 0;
  while (!fatal_error && (!fn_worklist.empty() || !nominal_worklist.empty() ||
                          !inst_worklist.empty())) {
    while (!fatal_error && !fn_worklist.empty()) {
      const Function* f = fn_worklist.back();
      fn_worklist.pop_back();
      const auto unit_opt = require_fn_unit(f);
      if (!unit_opt) {
        break;
      }
      const size_t unit_idx = *unit_opt;
      const Function* walked = f;
      if (program.m_HasConstFor && !f->m_SummarySkipped && f->m_Body &&
          ContainsConstFor(*f->m_Body) && expander.expand_concrete) {
        const Function*& exp = reach.expanded_non_generic[f];
        if (!exp) {
          exp = expander.expand_concrete(*f, unit_idx);
          reach.reachable_functions.insert(exp);
          fn_unit.emplace(exp, unit_idx);
          if (partition.exported.contains(f)) {
            partition.exported.insert(exp);
          }
          partition.functions[exp->m_LinkName] = exp;
          if (partition.cross_unit_inline) {
            partition.function_units.emplace(exp, unit_idx);
          }
        }
        walked = exp;
      }
      walk_function_body(*walked, unit_idx);
    }
    while (!fatal_error && !nominal_worklist.empty()) {
      const std::string_view name = nominal_worklist.back();
      nominal_worklist.pop_back();
      if (program.m_Structures) {
        if (const auto s_it = program.m_Structures->find(name);
            s_it != program.m_Structures->end()) {
          const Structure* s = s_it->second;
          if (s->m_Destructor) {
            mark_fn(s->m_Destructor);
          }
          if (s->m_InstanceOf && s->m_InstanceOf->m_Destructor && !s->m_Poisoned &&
              std::ranges::none_of(s->m_InstanceArgs,
                                   TypeMentionsAnyParameter)) {
            if (reach.reachable_generic_destructors.emplace(name).second) {
              auto call = std::make_shared<InstanceCall>();
              call->m_Generic = s->m_InstanceOf->m_Destructor;
              call->m_Args = s->m_InstanceArgs;
              const auto u = require_fn_unit(call->m_Generic);
              if (!u) {
                break;
              }
              queue_instance(call, call->m_Generic->m_Span, *u);
            }
          }
          if (s->m_Closure) {
            if (s->m_Closure->m_Generics.empty()) {
              mark_fn(s->m_Closure);
            } else if (s->m_InstanceOf && s->m_InstanceOf->m_Closure &&
                       std::ranges::none_of(s->m_InstanceArgs,
                                            TypeMentionsAnyParameter)) {
              auto call = std::make_shared<InstanceCall>();
              call->m_Generic = s->m_InstanceOf->m_Closure;
              call->m_Args = s->m_InstanceArgs;
              const auto u = require_fn_unit(call->m_Generic);
              if (!u) {
                break;
              }
              queue_instance(call, call->m_Generic->m_Span, *u);
            }
          }
          for (const auto& field : s->m_Fields) {
            mark_type(field.m_Type);
          }
          for (const auto& arg : s->m_InstanceArgs) {
            mark_type(arg);
          }
          continue;
        }
      }
      if (program.m_Enumerations) {
        if (const auto e_it = program.m_Enumerations->find(name);
            e_it != program.m_Enumerations->end()) {
          const Enumeration* en = e_it->second;
          if (en->m_Destructor) {
            mark_fn(en->m_Destructor);
          }
          if (en->m_InstanceOf && en->m_InstanceOf->m_Destructor && !en->m_Poisoned &&
              std::ranges::none_of(en->m_InstanceArgs,
                                   TypeMentionsAnyParameter)) {
            if (reach.reachable_generic_destructors.emplace(name).second) {
              auto call = std::make_shared<InstanceCall>();
              call->m_Generic = en->m_InstanceOf->m_Destructor;
              call->m_Args = en->m_InstanceArgs;
              const auto u = require_fn_unit(call->m_Generic);
              if (!u) {
                break;
              }
              queue_instance(call, call->m_Generic->m_Span, *u);
            }
          }
          if (en->m_ReprType) {
            mark_type(*en->m_ReprType);
          }
          for (const auto& variant : en->m_Variants) {
            for (const auto& field : variant.m_Fields) {
              mark_type(field.m_Type);
            }
          }
          for (const auto& arg : en->m_InstanceArgs) {
            mark_type(arg);
          }
        }
      }
    }
    if (!fatal_error && !inst_worklist.empty()) {
      const InstReq req = std::move(inst_worklist.back());
      inst_worklist.pop_back();
      if (expander.instantiate) {
        expander.instantiate(req.call, req.span, req.span_unit);
      }
      while (!fatal_error && walked_instances < partition.instances.size()) {
        const size_t idx = walked_instances++;
        const size_t inst_unit = idx < partition.instance_units.size()
                                     ? partition.instance_units[idx]
                                     : 0;
        walk_function_body(*partition.instances[idx], inst_unit);
      }
    }
  }
  if (fatal_error) {
    return std::unexpected(std::move(*fatal_error));
  }
  return reach;
}

}  // namespace Agni
