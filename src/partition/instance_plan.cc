#include "partition/instance_plan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/instance_counters.h"
#include "partition/instance_queries.h"
#include "partition/instance_recheck.h"
#include "partition/instance_shards.h"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// Runs on normal return and on unwind (when callbacks into sema/borrow still
// throw Stop prior to Wave R6e). Does not itself depend on EH.
struct MergeDiagnosticsGuard {
  Source& root;
  size_t root_start;
  std::vector<std::pair<const Source*, size_t>> starts;

  template <typename Units>
  MergeDiagnosticsGuard(Source& root_in, const Units& units)
      : root(root_in), root_start(root_in.m_Diagnostics.size()) {
    starts.reserve(units.size());
    for (const auto& unit : units) {
      starts.emplace_back(unit->source, unit->source->m_Diagnostics.size());
    }
  }

  ~MergeDiagnosticsGuard() {
    for (const auto& [source, start] : starts) {
      if (source != &root && start < source->m_Diagnostics.size()) {
        root.m_Diagnostics.insert(
            root.m_Diagnostics.end(),
            source->m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(start),
            source->m_Diagnostics.end());
      }
    }
    std::stable_sort(
        root.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(root_start),
        root.m_Diagnostics.end(), [](const Diagnostic& a, const Diagnostic& b) {
          return a.m_Sequence < b.m_Sequence;
        });
  }

  MergeDiagnosticsGuard(const MergeDiagnosticsGuard&) = delete;
  MergeDiagnosticsGuard& operator=(const MergeDiagnosticsGuard&) = delete;
};

void PlaceInstancesIn(Program& program, Partition& result,
                      InstanceCounters counters, InstanceCheck& check);

void MarkGenericUnitExports(const Program& program, Partition& result) {
  for (size_t u = 0; u < program.units.size(); ++u) {
    for (const auto& f : program.units[u]->module.functions) {
      if (!f.generics.empty()) {
        // D116: an instance in another CGU may call this unit's private
        // functions.
        for (const auto& g : program.units[u]->module.functions) {
          if (g.generics.empty()) {
            result.exported.insert(&g);
            if (g.async_poll) {
              result.exported.insert(g.async_poll);
            }
          }
        }
        for (const auto& gp : program.units[u]->module.synthesized_methods) {
          if (gp->generics.empty()) {
            result.exported.insert(gp.get());
            if (gp->async_poll) {
              result.exported.insert(gp->async_poll);
            }
          }
        }
        break;
      }
    }
  }
}

}  // namespace

// HX1.4 (L1438): an instance error lands in the source of the unit that
// declares the generic (a std unit, another module); only the entry source is
// reported, so the diagnostics move there as the borrow check does (D202), or
// the build exits 1 with no diagnostic. Merged on success too, like
// check_borrows, so a diagnostic recorded without a Stop is not dropped.
void PlaceInstances(Program& program, Partition& result,
                    InstanceCounters counters, InstanceCheck& check) {
  if (program.units.empty()) {
    PlaceInstancesIn(program, result, counters, check);
    return;
  }
  MergeDiagnosticsGuard guard(*program.units[0]->source, program.units);
  PlaceInstancesIn(program, result, counters, check);
}

namespace {
// Visit nested calls in first-use order. Under reachability pruning a
// generic destructor can create new instances during this traversal.
template <typename Discover>
void PlaceRoots(Partition& result, Cgu& cgu, const Instantiator& instantiator,
                std::vector<size_t>& roots, Discover discover) {
  std::vector<bool> placed(result.instances.size(), false);
  std::vector<size_t> order;
  std::set<size_t> providers;
  std::set<std::string> layout_types;
  for (size_t at = 0; at < roots.size(); ++at) {
    const size_t index = roots[at];
    if (index >= placed.size()) {
      placed.resize(result.instances.size(), false);
    }
    if (placed[index]) {
      continue;
    }
    placed[index] = true;
    order.push_back(index);
    providers.insert(instantiator.owners_[index]);
    if ((cgu.whole_program || instantiator.owners_[index] != cgu.unit) &&
        index < instantiator.templates_.size() &&
        instantiator.templates_[index]) {
      cgu.generic_providers.emplace_back(instantiator.owners_[index],
                                         instantiator.templates_[index]);
    }
    for (const auto& argument : instantiator.args_of_[index]) {
      CollectNamedTypes(argument, layout_types);
    }
    providers.insert(instantiator.callee_units_[index].begin(),
                     instantiator.callee_units_[index].end());
    for (size_t callee : instantiator.callees_[index]) {
      roots.push_back(callee);
    }
    discover(index);
  }
  SortUniqueGenericProviders(cgu.generic_providers);
  // P2 b7 (D-P2.49): owned instances live in the instance shards; this CGU
  // only declares the ones it calls. Its key keeps the providers and layouts
  // below (coarse: the declarations need only the generics' signatures,
  // D-P2.51).
  if (!result.instances_owned) {
    for (size_t index : order) {
      cgu.fns.push_back(
          {result.instance_units[index], result.instances[index].get()});
    }
    result.instances_placed += order.size();
  }
  for (size_t unit : providers) {
    if (cgu.whole_program || unit != cgu.unit) {
      cgu.providers.push_back(unit);
    }
  }
  cgu.layout_types.assign(layout_types.begin(), layout_types.end());
}

void FinishPlacement(Program& program, Instantiator& instantiator,
                     Partition& result, InstanceCheck& check,
                     uint64_t* borrow_work) {
  // P2 a4: each instance's own layout roots, for a CGU that imports it
  // (copy_key).
  result.instance_layout_types.resize(result.instances.size());
  for (size_t i = 0;
       i < result.instances.size() && i < instantiator.args_of_.size(); ++i) {
    std::set<std::string> names;
    for (const auto& argument : instantiator.args_of_[i]) {
      CollectNamedTypes(argument, names);
    }
    result.instance_layout_types[i].assign(names.begin(), names.end());
  }
  instantiator.FinishFrameLayouts();
  if (result.instances_owned) {
    AssignInstanceShards(program, instantiator, result);
  }
  for (const auto& f : result.instances) {
    result.functions.emplace(f->link_name, f.get());
  }
  check(program, instantiator, result, borrow_work);
}

void PlaceInstancesIn(Program& program, Partition& result,
                      InstanceCounters counters, InstanceCheck& check) {
  AstArenaScope arena_scope(ensure_arena(result).get());
  bool any = false;
  for (size_t u = 0; u < program.units.size(); ++u) {
    for (const auto& f : program.units[u]->module.functions) {
      if (!f.generics.empty() || (f.body && ContainsConstFor(*f.body))) {
        any = true;
        break;
      }
    }
    for (const auto& fp : program.units[u]->module.synthesized_methods) {
      if (!fp->generics.empty() || (fp->body && ContainsConstFor(*fp->body))) {
        any = true;
        break;
      }
    }
    if (any) {
      break;
    }
  }
  MarkGenericUnitExports(program, result);
  if (!any) {
    return;  // no generic fn or const for: nothing to walk (gen_project stays
             // as before)
  }
  Instantiator instantiator(program, result, counters);
  // UA.2: expand any non-generic functions holding `const for` before rooting
  // instances.
  std::unordered_map<const Function*, const Function*> expanded_non_generic;
  for (auto& cgu : result.cgus) {
    for (auto& entry : cgu.fns) {
      const Function* orig = entry.function;
      if (!orig->generics.empty() || !orig->body ||
          !ContainsConstFor(*orig->body)) {
        continue;
      }
      const Function*& exp = expanded_non_generic[orig];
      if (!exp) {
        exp = instantiator.ExpandConcrete(*orig, entry.unit);
        if (instantiator.Bailed()) {
          return;
        }
        if (result.exported.contains(orig)) {
          result.exported.insert(exp);
        }
        result.functions[exp->link_name] = exp;
      }
      entry.function = exp;
    }
  }
  // c5 slice 5: drop glue of a concrete instance of a generic struct with a
  // destructor calls that destructor's instance; every CGU gets it
  // (program.structures is name-ordered, so the order is deterministic;
  // narrowing to CGUs whose drop glue reaches it = debt). Instantiating a
  // generic fn (or a destructor) makes struct instances on demand
  // (substitute_instance_type: `Holder<T>` in `wrap<u8>`, an instance's fields,
  // enum payloads), so instantiate every CGU's calls and every destructor to a
  // fixpoint first: each round roots the destructors of the struct instances
  // the previous round made.
  std::map<std::string, std::shared_ptr<InstanceCall>>
      destructors;  // by struct name
  std::vector<size_t> owns;
  owns.reserve(result.cgus.size());
  for (const auto& cgu : result.cgus) {
    owns.push_back(cgu.fns.size());
  }
  const auto own_roots = [&](size_t c, std::vector<size_t>& roots) {
    const auto& cgu = result.cgus[c];
    for (size_t i = 0; i < owns[c]; ++i) {
      const auto [unit, function] = cgu.fns[i];
      auto visit = [&](const Expr& e) {
        if (instantiator.Bailed()) {
          return;
        }
        if (e.instance_call) {
          roots.push_back(
              instantiator.Instantiate(e.instance_call, e.span, unit));
          if (instantiator.Bailed()) {
            return;
          }
        }
        if (e.dyn_slot_calls) {  // d1b: a generic instance's vtable slots
          for (const auto& call : *e.dyn_slot_calls) {
            if (call) {
              roots.push_back(instantiator.Instantiate(call, e.span, unit));
              if (instantiator.Bailed()) {
                return;
              }
            }
          }
        }
      };
      if (function->body) {
        WalkStmt(*function->body, visit);
        if (instantiator.Bailed()) {
          return;
        }
      }
    }
  };
  for (bool grew = true; grew;) {
    std::vector<std::pair<std::string, std::shared_ptr<InstanceCall>>> fresh;
    for (const auto& [name, s] : *program.structures) {
      if (!s->instance_of || !s->instance_of->destructor || s->poisoned) {
        continue;
      }
      if (std::any_of(
              s->instance_args.begin(), s->instance_args.end(),
              [](const Type& t) { return TypeMentionsAnyParameter(t); })) {
        continue;
      }
      if (destructors.contains(name)) {
        continue;
      }
      auto call = std::make_shared<InstanceCall>();
      call->generic = s->instance_of->destructor;
      call->args = s->instance_args;
      fresh.emplace_back(name, std::move(call));
    }
    // c5 slice 7 (D486): generic enum destructors root the same way.
    for (const auto& [name, en] : *program.enumerations) {
      if (!en->instance_of || !en->instance_of->destructor || en->poisoned ||
          destructors.contains(name) ||
          std::any_of(
              en->instance_args.begin(), en->instance_args.end(),
              [](const Type& t) { return TypeMentionsAnyParameter(t); })) {
        continue;
      }
      auto call = std::make_shared<InstanceCall>();
      call->generic = en->instance_of->destructor;
      call->args = en->instance_args;
      fresh.emplace_back(name, std::move(call));
    }
    // Collected first: instantiating below inserts into program.structures /
    // enumerations.
    std::ranges::sort(
        fresh, [](const auto& a, const auto& b) { return a.first < b.first; });
    const size_t before =
        program.structures->size() + program.enumerations->size();
    for (auto& [name, call] : fresh) {
      instantiator.Instantiate(call, call->generic->span,
                               instantiator.UnitDeclaring(call->generic));
      if (instantiator.Bailed()) {
        return;
      }
      destructors.emplace(std::move(name), std::move(call));
    }
    std::vector<size_t> scratch;
    for (size_t c = 0; c < result.cgus.size(); ++c) {
      own_roots(c,
                scratch);  // memoized: later rounds only look the instances up
      if (instantiator.Bailed()) {
        return;
      }
    }
    grew = !fresh.empty() ||
           program.structures->size() + program.enumerations->size() != before;
  }
  for (size_t c = 0; c < result.cgus.size(); ++c) {
    auto& cgu = result.cgus[c];
    std::vector<size_t> roots;
    roots.reserve(destructors.size());
    for (const auto& [name, call] : destructors) {
      roots.push_back(
          instantiator.Instantiate(call, call->generic->span,
                                   instantiator.UnitDeclaring(call->generic)));
      if (instantiator.Bailed()) {
        return;
      }
    }
    own_roots(c, roots);
    if (instantiator.Bailed()) {
      return;
    }

    PlaceRoots(result, cgu, instantiator, roots, [](size_t) {});
  }
  FinishPlacement(program, instantiator, result, check, nullptr);
}
}  // namespace

ReachablePlan::ReachablePlan() = default;
ReachablePlan::~ReachablePlan() = default;
// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
ReachablePlan::ReachablePlan(ReachablePlan&&) noexcept = default;
ReachablePlan& ReachablePlan::operator=(ReachablePlan&&) noexcept = default;

std::expected<ReachablePlan, ReachabilityError> PlanReachableInstances(
    Program& program, Partition& result, const ReachabilityOptions& opts,
    const ReachabilityReplay& replay, InstanceCounters counters) {
  AstArenaScope arena_scope(ensure_arena(result).get());
  ReachablePlan plan;
  std::optional<ReachabilityError> reach_error;
  MarkGenericUnitExports(program, result);
  auto run = [&] {
    plan.instantiator =
        std::make_unique<Instantiator>(program, result, counters);
    ReachabilityExpander expander{
        [&](const Function& f, size_t unit) -> const Function* {
          return plan.instantiator->ExpandConcrete(f, unit);
        },
        [&](const std::shared_ptr<const InstanceCall>& call, Span span,
            size_t span_unit) {
          (void)plan.instantiator->Instantiate(call, span, span_unit);
        },
    };
    auto reach = ComputeReachability(program, result, opts, expander, replay);
    if (!reach) {
      reach_error = std::move(reach).error();
      return;
    }
    plan.reach = std::move(*reach);
  };
  if (program.units.empty()) {
    run();
  } else {
    MergeDiagnosticsGuard guard(*program.units[0]->source, program.units);
    run();
  }
  if (reach_error) {
    return std::unexpected(std::move(*reach_error));
  }
  return plan;
}

namespace {
void CollectGenericDestructorsForFn(
    const Program& program, const Function& f, size_t fn_unit,
    const Reachability& reach, const ReachabilityReplay& replay,
    Instantiator& instantiator,
    std::unordered_set<std::string, StringHash, std::equal_to<>>& seen_nominals,
    std::vector<size_t>& roots) {
  if (reach.reachable_generic_destructors.empty()) {
    return;
  }
  std::vector<std::string> pending_nominals;
  auto push_nominal = [&](std::string_view name) {
    if (!name.empty() && name != "void" && !seen_nominals.contains(name)) {
      pending_nominals.emplace_back(name);
      seen_nominals.emplace(name);
    }
  };
  auto push_type = [&](const Type& root_type) {
    CollectConcreteNominals(root_type, push_nominal);
  };
  push_type(f.result);
  for (const auto& p : f.parameters) {
    push_type(p.type);
  }
  if (f.async_op) {
    push_type(f.async_op->type);
  }
  if (f.summary_skipped) {
    if (const auto* outgoing = replay.Outgoing(fn_unit, f)) {
      for (const auto& nom : outgoing->nominal_types) {
        push_nominal(nom);
      }
    }
  } else if (f.body) {
    WalkReachStmt(*f.body, [](const Expr&) {}, push_type);
  }
  while (!pending_nominals.empty()) {
    const std::string name = std::move(pending_nominals.back());
    pending_nominals.pop_back();
    if (program.structures) {
      if (const auto s_it = program.structures->find(name);
          s_it != program.structures->end()) {
        const Structure* s = s_it->second;
        if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
            reach.reachable_generic_destructors.contains(name)) {
          auto call = std::make_shared<InstanceCall>();
          call->generic = s->instance_of->destructor;
          call->args = s->instance_args;
          roots.push_back(instantiator.Instantiate(
              call, call->generic->span,
              instantiator.UnitDeclaring(call->generic)));
          if (instantiator.Bailed()) {
            return;
          }
        }
        for (const auto& field : s->fields) {
          push_type(field.type);
        }
        for (const auto& arg : s->instance_args) {
          push_type(arg);
        }
        continue;
      }
    }
    if (program.enumerations) {
      if (const auto e_it = program.enumerations->find(name);
          e_it != program.enumerations->end()) {
        const Enumeration* en = e_it->second;
        if (en->instance_of && en->instance_of->destructor && !en->poisoned &&
            reach.reachable_generic_destructors.contains(name)) {
          auto call = std::make_shared<InstanceCall>();
          call->generic = en->instance_of->destructor;
          call->args = en->instance_args;
          roots.push_back(instantiator.Instantiate(
              call, call->generic->span,
              instantiator.UnitDeclaring(call->generic)));
          if (instantiator.Bailed()) {
            return;
          }
        }
        if (en->repr_type) {
          push_type(*en->repr_type);
        }
        for (const auto& variant : en->variants) {
          for (const auto& field : variant.fields) {
            push_type(field.type);
          }
        }
        for (const auto& arg : en->instance_args) {
          push_type(arg);
        }
      }
    }
  }
}
}  // namespace

void FinalizeReachableInstances(Program& program, Partition& result,
                                ReachablePlan& plan,
                                const ReachabilityReplay& replay,
                                InstanceCheck& check, uint64_t* borrow_work) {
  if (!plan.instantiator) {
    return;
  }
  AstArenaScope arena_scope(ensure_arena(result).get());
  auto finalize = [&] {
    auto& instantiator = *plan.instantiator;
    const size_t n_inst = result.instances.size();
    if (n_inst == 0) {
      RecheckInstances(program, result, {}, borrow_work,
                       instantiator.WorkCounters());
      return;
    }
    std::vector<size_t> owns;
    owns.reserve(result.cgus.size());
    for (const auto& cgu : result.cgus) {
      owns.push_back(cgu.fns.size());
    }
    for (size_t c = 0; c < result.cgus.size(); ++c) {
      auto& cgu = result.cgus[c];
      std::vector<size_t> roots;
      std::unordered_set<std::string, StringHash, std::equal_to<>>
          seen_nominals;
      std::unordered_set<size_t> replayed_units;
      for (size_t i = 0; i < owns[c]; ++i) {
        const auto [unit, function] = cgu.fns[i];
        CollectGenericDestructorsForFn(program, *function, unit, plan.reach,
                                       replay, instantiator, seen_nominals,
                                       roots);
        if (instantiator.Bailed()) {
          return;
        }
        if (function->summary_skipped) {
          auto place_calls =
              [&](std::span<const ReachabilityReplay::Call> calls) {
                for (const auto& call : calls) {
                  if (call && call->generic && !call->generic->builtin) {
                    roots.push_back(instantiator.Instantiate(
                        call, call->generic->span, unit));
                    if (instantiator.Bailed()) {
                      return;
                    }
                  }
                }
              };
          place_calls(replay.FunctionCalls(*function));
          if (instantiator.Bailed()) {
            return;
          }
          if (unit < replay.by_unit.size() &&
              replayed_units.insert(unit).second) {
            place_calls(replay.by_unit[unit]);
            if (instantiator.Bailed()) {
              return;
            }
          }
        } else if (function->body) {
          auto visit = [&](const Expr& e) {
            if (instantiator.Bailed()) {
              return;
            }
            if (e.instance_call && !e.instance_call->generic->builtin) {
              roots.push_back(
                  instantiator.Instantiate(e.instance_call, e.span, unit));
              if (instantiator.Bailed()) {
                return;
              }
            }
            if (e.dyn_slot_calls) {
              for (const auto& call : *e.dyn_slot_calls) {
                if (call) {
                  roots.push_back(instantiator.Instantiate(call, e.span, unit));
                  if (instantiator.Bailed()) {
                    return;
                  }
                }
              }
            }
          };
          WalkStmt(*function->body, visit);
          if (instantiator.Bailed()) {
            return;
          }
        }
      }

      PlaceRoots(result, cgu, instantiator, roots, [&](size_t index) {
        if (instantiator.Bailed()) {
          return;
        }
        CollectGenericDestructorsForFn(
            program, *result.instances[index], result.instance_units[index],
            plan.reach, replay, instantiator, seen_nominals, roots);
      });
      if (instantiator.Bailed()) {
        return;
      }
    }
    FinishPlacement(program, instantiator, result, check, borrow_work);
  };
  if (program.units.empty()) {
    finalize();
  } else {
    MergeDiagnosticsGuard guard(*program.units[0]->source, program.units);
    finalize();
  }
}

bool InstanceRecheckForced() { return !RecheckMode().empty(); }

}  // namespace Agni
