#include "partition/codegen_units.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
// D36: the source size one bucket covers.
constexpr size_t kBucketBytes = 65536;
const Function* ExpandedFunction(const Reachability* reach, const Function& f) {
  if (reach) {
    if (const auto it = reach->expanded_non_generic.find(&f);
        it != reach->expanded_non_generic.end()) {
      return it->second;
    }
  }
  return &f;
}

void AssignFunctions(std::span<Cgu> units,
                     std::span<const Function* const> live_fns,
                     const Reachability* reach) {
  const size_t index = units.front().unit;
  const size_t buckets = units.size();
  if (buckets == 1) {
    for (const Function* f : live_fns) {
      units.front().fns.push_back({index, ExpandedFunction(reach, *f)});
      if (f->async_poll) {
        units.front().fns.push_back({index, f->async_poll});
      }
    }
  } else {
    // R10.3: greedy LPT bin-packing by function source span weight across
    // `buckets` keeps bucketed units balanced while preserving declaration
    // order inside each bucket.
    struct BucketItem {
      const Function* fn;
      const Function* poll;
      size_t order;
      size_t weight;
    };
    std::vector<BucketItem> items;
    items.reserve(live_fns.size());
    const auto span_weight = [](const Function& f) -> size_t {
      return f.span.m_End > f.span.m_Start ? f.span.m_End - f.span.m_Start : 0;
    };
    for (const Function* f : live_fns) {
      size_t w = span_weight(*f) + 64;
      if (f->async_poll) {
        w += span_weight(*f->async_poll);
      }
      items.push_back(
          {ExpandedFunction(reach, *f), f->async_poll, items.size(), w});
    }
    std::vector<size_t> order(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
      order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      if (items[a].weight != items[b].weight) {
        return items[a].weight > items[b].weight;
      }
      return items[a].order < items[b].order;
    });
    std::vector<size_t> bucket_weights(buckets, 0);
    std::vector<size_t> assigned(items.size(), 0);
    for (const size_t i : order) {
      const auto best =
          std::min_element(bucket_weights.begin(), bucket_weights.end());
      const size_t bucket = static_cast<size_t>(best - bucket_weights.begin());
      assigned[i] = bucket;
      bucket_weights[bucket] += items[i].weight;
    }
    for (size_t i = 0; i < items.size(); ++i) {
      auto& dest = units[assigned[i]].fns;
      dest.push_back({index, items[i].fn});
      if (items[i].poll) {
        dest.push_back({index, items[i].poll});
      }
    }
  }
}

}  // namespace

void PopulateMemoryNames(const Program& program, Partition& result) {
  auto is_memory = [&](const Type& type) -> bool {
    if (type.form == Type::Array) {
      return type.length != Type::unsized;
    }
    if (type.null_niche()) {
      return false;
    }
    if (type.form == Type::Optional || type.form == Type::Result) {
      return true;
    }
    return type.form == Type::Named &&
           result.memory_names.contains(type.name.str());
  };
  const size_t est = (program.structures ? program.structures->size() : 0) +
                     (program.enumerations ? program.enumerations->size() : 0);
  result.memory_names.reserve(est);
  if (program.structures) {
    for (const auto& entry : *program.structures) {
      if (!entry.second->distinct) {
        result.memory_names.insert(entry.first);
      }
    }
  }
  if (program.enumerations) {
    for (const auto& entry : *program.enumerations) {
      if (!entry.second->has_backing_int()) {
        result.memory_names.insert(entry.first);
      }
    }
  }
  if (program.structures) {
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto& entry : *program.structures) {
        if (entry.second->distinct &&
            !result.memory_names.contains(entry.first) &&
            is_memory(entry.second->fields[0].type)) {
          result.memory_names.insert(entry.first);
          changed = true;
        }
      }
    }
  }
}

void MarkConformanceExports(const Program& program, Partition& result) {
  // R4d d1: a vtable (emitted in whichever CGU coerces `&T` to `&I`) points at
  // T's conformance methods, so they are `hidden`. The set depends only on the
  // conformance's own unit, so a cached object of that unit stays valid.
  for (const auto& [key, met] : program.conformance_methods) {
    if (met.first && met.first->generics.empty()) {
      result.exported.insert(met.first);
    }
  }
  for (const auto& unit : program.units) {
    for (const auto& f : unit->module.functions) {
      if (f.conformance_statement && f.generics.empty()) {
        result.exported.insert(&f);
      }
    }
    for (const auto& fp : unit->module.synthesized_methods) {
      if (fp->conformance_statement && fp->generics.empty()) {
        result.exported.insert(fp.get());
      }
    }
  }
}

void InitializePartition(const Program& program, Partition& result,
                         PartitionStrategy strategy,
                         InstancePlacement placement) {
  result.instances_owned = strategy != PartitionStrategy::kWholeProgram &&
                           placement == InstancePlacement::kOwned;
  result.cross_unit_inline = strategy == PartitionStrategy::kCrossUnit;
  result.cross_unit_budget = {};
  size_t est_fns = 0, est_consts = 0, est_globals = 0;
  for (const auto& unit : program.units) {
    est_fns +=
        unit->module.functions.size() + unit->module.synthesized_methods.size();
    est_consts += unit->module.constants.size();
    est_globals += unit->module.globals.size();
  }
  result.functions.reserve(est_fns);
  if (strategy == PartitionStrategy::kCrossUnit) {
    result.function_units.reserve(est_fns);
  }
  result.constants.reserve(est_consts);
  result.statics.reserve(est_globals);
  for (size_t index = 0; index < program.units.size(); ++index) {
    const auto& unit = program.units[index];
    auto add_fn = [&](const Function& f) {
      if (!f.generics.empty()) {
        return;  // D115: generic bodies lower per instance (R4c c4)
      }
      result.functions.emplace(f.link_name, &f);
      if (strategy == PartitionStrategy::kCrossUnit) {
        result.function_units.emplace(&f, index);
      }
      if (f.async_poll) {
        // R9 step 4: an async fn's state-machine poll lowers beside it.
        result.functions.emplace(f.async_poll->link_name, f.async_poll);
      }
    };
    for (const auto& f : unit->module.functions) {
      add_fn(f);
    }
    for (const auto& fp : unit->module.synthesized_methods) {
      add_fn(*fp);
    }
    for (const auto& c : unit->module.constants) {
      result.constants.emplace(c.link_name, &c);
    }
    for (const auto& g : unit->module.globals) {
      if (g.c_extern) {
        result.foreign_globals.emplace(
            g.link_name.empty() ? g.name : g.link_name, &g);
      }
      if (g.is_static) {
        result.statics.emplace(g.link_name, &g);
      }
    }
  }
}

void DiscardPartitionReplay(Program& program, Partition& result,
                            PartitionStrategy strategy,
                            InstancePlacement placement) {
  // Concrete generic async frames live in Program, but their async_fn
  // points into the partition. A failed replay can leave even a partially
  // transformed frame behind. Restore the template-only state before
  // normal reachability walks the operation types again.
  if (program.partition_mutated_async) {
    for (const auto& op : program.structure_instances) {
      if (op->instance_of && op->instance_of->async_fn && op->async_fn) {
        op->async_fn = nullptr;
        op->async_slots.clear();
        op->async_states = 0;
        op->fields.clear();
      }
    }
  }
  result = Partition{};
  InitializePartition(program, result, strategy, placement);
}

void BuildCodegenUnits(const Program& program, Partition& result,
                       PartitionStrategy strategy, const Reachability* reach) {
  for (size_t index = 0; index < program.units.size(); ++index) {
    const auto& mod = program.units[index]->module;
    for (const auto& f : mod.functions) {
      if (f.c_abi == Function::CAbi::Extern &&
          (!reach || reach->reachable_extern_functions.contains(&f))) {
        result.reached_extern_functions.emplace_back(index, &f);
      }
    }
    for (const auto& g : mod.globals) {
      if (g.c_extern &&
          (!reach || reach->reachable_extern_globals.contains(&g))) {
        result.reached_extern_globals.emplace_back(index, &g);
      }
    }
  }

  auto fn_kept = [&](const Function& f) {
    return f.generics.empty() &&
           (!reach || reach->reachable_functions.contains(&f));
  };
  if (strategy == PartitionStrategy::kWholeProgram) {
    Cgu whole;
    whole.whole_program = true;
    whole.entry = true;
    whole.statics = !reach || !reach->reachable_statics.empty();
    for (size_t index : program.order) {
      for (const auto& f : program.units[index]->module.functions) {
        if (!fn_kept(f)) {
          continue;
        }
        whole.fns.push_back({index, ExpandedFunction(reach, f)});
        if (f.async_poll) {
          whole.fns.push_back({index, f.async_poll});
        }
      }
      for (const auto& fp : program.units[index]->module.synthesized_methods) {
        if (!fn_kept(*fp)) {
          continue;
        }
        whole.fns.push_back({index, ExpandedFunction(reach, *fp)});
        if (fp->async_poll) {
          whole.fns.push_back({index, fp->async_poll});
        }
      }
    }
    result.cgus.push_back(std::move(whole));
    return;
  }

  result.cgus.reserve(program.order.size());
  if (strategy == PartitionStrategy::kCrossUnit) {
    result.unit_buckets.assign(program.units.size(), 1);
    // G0.3 A3: a single-file build gives the root and its modules an empty
    // package id, so only std is not the root there.
    result.unit_origins.resize(program.units.size(), CopyOrigin::kRoot);
    for (size_t index = 0; index < program.units.size(); ++index) {
      const auto& unit = *program.units[index];
      result.unit_origins[index] = unit.shipped_std ? CopyOrigin::kStandard
                                   : same_package(unit, *program.units[0])
                                       ? CopyOrigin::kRoot
                                       : CopyOrigin::kDependency;
    }
  }
  for (size_t index : program.order) {
    const auto& unit = *program.units[index];
    const auto& functions = unit.module.functions;
    const bool has_static =
        std::any_of(unit.module.globals.begin(), unit.module.globals.end(),
                    [&](const auto& g) {
                      return g.is_static &&
                             (!reach || reach->reachable_statics.contains(&g));
                    });
    std::vector<const Function*> live_fns;
    live_fns.reserve(functions.size() + unit.module.synthesized_methods.size());
    for (const auto& f : functions) {
      if (fn_kept(f)) {
        live_fns.push_back(&f);
      }
    }
    for (const auto& fp : unit.module.synthesized_methods) {
      if (fn_kept(*fp)) {
        live_fns.push_back(fp.get());
      }
    }
    if (reach && index != 0 && live_fns.empty() && !has_static) {
      continue;
    }
    // D36: round the unit size up to a whole number of buckets.
    const size_t bytes = unit.source->m_Text.size();
    const size_t buckets =
        std::max<size_t>(1, bytes == 0 ? 0 : (bytes - 1) / kBucketBytes + 1);
    const size_t first = result.cgus.size();
    if (strategy == PartitionStrategy::kCrossUnit) {
      result.unit_buckets[index] = buckets;
    }
    for (size_t bucket = 0; bucket < buckets; ++bucket) {
      Cgu cgu;
      cgu.unit = index;
      cgu.bucket = bucket;
      cgu.buckets = buckets;
      result.cgus.push_back(std::move(cgu));
    }
    AssignFunctions(std::span<Cgu>(result.cgus).subspan(first, buckets),
                    live_fns, reach);
    if (buckets > 1) {
      const bool keep_empty_zero =
          reach ? (index == 0 || has_static)
                : ((functions.empty() &&
                    unit.module.synthesized_methods.empty()) ||
                   has_static);
      const auto begin =
          result.cgus.begin() + static_cast<std::ptrdiff_t>(first);
      const auto kept =
          std::remove_if(begin, result.cgus.end(), [&](const Cgu& cgu) {
            return cgu.fns.empty() && (!keep_empty_zero || cgu.bucket != 0);
          });
      result.cgus.erase(kept, result.cgus.end());
    }
    if (first < result.cgus.size()) {
      result.cgus[first].statics = reach ? has_static : true;
    }
  }
  // The entry point (and the fault hooks) go to the first CGU of unit 0.
  for (auto& cgu : result.cgus) {
    if (cgu.unit == 0) {
      cgu.entry = true;
      break;
    }
  }
}

void IndexPlacedInstances(Partition& result) {
  for (size_t i = 0; i < result.instances.size(); ++i) {
    result.function_units.emplace(result.instances[i].get(),
                                  result.instance_units[i]);
    result.instance_indices.emplace(result.instances[i].get(), i);
  }
}

}  // namespace Agni
