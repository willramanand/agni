#include "partition/CodegenUnits.hpp"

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
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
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
      if (f->m_AsyncPoll) {
        units.front().fns.push_back({index, f->m_AsyncPoll});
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
      return f.m_Span.m_End > f.m_Span.m_Start ? f.m_Span.m_End - f.m_Span.m_Start : 0;
    };
    for (const Function* f : live_fns) {
      size_t w = span_weight(*f) + 64;
      if (f->m_AsyncPoll) {
        w += span_weight(*f->m_AsyncPoll);
      }
      items.push_back(
          {ExpandedFunction(reach, *f), f->m_AsyncPoll, items.size(), w});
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
    if (type.m_Form == Type::Form::Array) {
      return type.m_Length != Type::k_Unsized;
    }
    if (type.NullNiche()) {
      return false;
    }
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Result) {
      return true;
    }
    return type.m_Form == Type::Form::Named &&
           result.memory_names.contains(type.m_Name.Str());
  };
  const size_t est = (program.m_Structures ? program.m_Structures->size() : 0) +
                     (program.m_Enumerations ? program.m_Enumerations->size() : 0);
  result.memory_names.reserve(est);
  if (program.m_Structures) {
    for (const auto& entry : *program.m_Structures) {
      if (!entry.second->m_Distinct) {
        result.memory_names.insert(entry.first);
      }
    }
  }
  if (program.m_Enumerations) {
    for (const auto& entry : *program.m_Enumerations) {
      if (!entry.second->HasBackingInt()) {
        result.memory_names.insert(entry.first);
      }
    }
  }
  if (program.m_Structures) {
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto& entry : *program.m_Structures) {
        if (entry.second->m_Distinct &&
            !result.memory_names.contains(entry.first) &&
            is_memory(entry.second->m_Fields[0].m_Type)) {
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
  for (const auto& [key, met] : program.m_ConformanceMethods) {
    if (met.first && met.first->m_Generics.empty()) {
      result.exported.insert(met.first);
    }
  }
  for (const auto& unit : program.m_Units) {
    for (const auto& f : unit->m_Module.m_Functions) {
      if (f.m_ConformanceStatement && f.m_Generics.empty()) {
        result.exported.insert(&f);
      }
    }
    for (const auto& fp : unit->m_Module.m_SynthesizedMethods) {
      if (fp->m_ConformanceStatement && fp->m_Generics.empty()) {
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
  for (const auto& unit : program.m_Units) {
    est_fns +=
        unit->m_Module.m_Functions.size() + unit->m_Module.m_SynthesizedMethods.size();
    est_consts += unit->m_Module.m_Constants.size();
    est_globals += unit->m_Module.m_Globals.size();
  }
  result.functions.reserve(est_fns);
  if (strategy == PartitionStrategy::kCrossUnit) {
    result.function_units.reserve(est_fns);
  }
  result.constants.reserve(est_consts);
  result.statics.reserve(est_globals);
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    const auto& unit = program.m_Units[index];
    auto add_fn = [&](const Function& f) {
      if (!f.m_Generics.empty()) {
        return;  // D115: generic bodies lower per instance (R4c c4)
      }
      result.functions.emplace(f.m_LinkName, &f);
      if (strategy == PartitionStrategy::kCrossUnit) {
        result.function_units.emplace(&f, index);
      }
      if (f.m_AsyncPoll) {
        // R9 step 4: an async fn's state-machine poll lowers beside it.
        result.functions.emplace(f.m_AsyncPoll->m_LinkName, f.m_AsyncPoll);
      }
    };
    for (const auto& f : unit->m_Module.m_Functions) {
      add_fn(f);
    }
    for (const auto& fp : unit->m_Module.m_SynthesizedMethods) {
      add_fn(*fp);
    }
    for (const auto& c : unit->m_Module.m_Constants) {
      result.constants.emplace(c.m_LinkName, &c);
    }
    for (const auto& g : unit->m_Module.m_Globals) {
      if (g.m_CExtern) {
        result.foreign_globals.emplace(
            g.m_LinkName.empty() ? g.m_Name : g.m_LinkName, &g);
      }
      if (g.m_IsStatic) {
        result.statics.emplace(g.m_LinkName, &g);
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
  if (program.m_PartitionMutatedAsync) {
    for (const auto& op : program.m_StructureInstances) {
      if (op->m_InstanceOf && op->m_InstanceOf->m_AsyncFn && op->m_AsyncFn) {
        op->m_AsyncFn = nullptr;
        op->m_AsyncSlots.clear();
        op->m_AsyncStates = 0;
        op->m_Fields.clear();
      }
    }
  }
  result = Partition{};
  InitializePartition(program, result, strategy, placement);
}

void BuildCodegenUnits(const Program& program, Partition& result,
                       PartitionStrategy strategy, const Reachability* reach) {
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    const auto& mod = program.m_Units[index]->m_Module;
    for (const auto& f : mod.m_Functions) {
      if (f.m_CAbi == Function::CAbi::Extern &&
          (!reach || reach->reachable_extern_functions.contains(&f))) {
        result.reached_extern_functions.emplace_back(index, &f);
      }
    }
    for (const auto& g : mod.m_Globals) {
      if (g.m_CExtern &&
          (!reach || reach->reachable_extern_globals.contains(&g))) {
        result.reached_extern_globals.emplace_back(index, &g);
      }
    }
  }

  auto fn_kept = [&](const Function& f) {
    return f.m_Generics.empty() &&
           (!reach || reach->reachable_functions.contains(&f));
  };
  if (strategy == PartitionStrategy::kWholeProgram) {
    Cgu whole;
    whole.whole_program = true;
    whole.entry = true;
    whole.statics = !reach || !reach->reachable_statics.empty();
    for (size_t index : program.m_Order) {
      for (const auto& f : program.m_Units[index]->m_Module.m_Functions) {
        if (!fn_kept(f)) {
          continue;
        }
        whole.fns.push_back({index, ExpandedFunction(reach, f)});
        if (f.m_AsyncPoll) {
          whole.fns.push_back({index, f.m_AsyncPoll});
        }
      }
      for (const auto& fp : program.m_Units[index]->m_Module.m_SynthesizedMethods) {
        if (!fn_kept(*fp)) {
          continue;
        }
        whole.fns.push_back({index, ExpandedFunction(reach, *fp)});
        if (fp->m_AsyncPoll) {
          whole.fns.push_back({index, fp->m_AsyncPoll});
        }
      }
    }
    result.cgus.push_back(std::move(whole));
    return;
  }

  result.cgus.reserve(program.m_Order.size());
  if (strategy == PartitionStrategy::kCrossUnit) {
    result.unit_buckets.assign(program.m_Units.size(), 1);
    // G0.3 A3: a single-file build gives the root and its modules an empty
    // package id, so only std is not the root there.
    result.unit_origins.resize(program.m_Units.size(), CopyOrigin::kRoot);
    for (size_t index = 0; index < program.m_Units.size(); ++index) {
      const auto& unit = *program.m_Units[index];
      result.unit_origins[index] = unit.m_ShippedStd ? CopyOrigin::kStandard
                                   : SamePackage(unit, *program.m_Units[0])
                                       ? CopyOrigin::kRoot
                                       : CopyOrigin::kDependency;
    }
  }
  for (size_t index : program.m_Order) {
    const auto& unit = *program.m_Units[index];
    const auto& functions = unit.m_Module.m_Functions;
    const bool has_static =
        std::any_of(unit.m_Module.m_Globals.begin(), unit.m_Module.m_Globals.end(),
                    [&](const auto& g) {
                      return g.m_IsStatic &&
                             (!reach || reach->reachable_statics.contains(&g));
                    });
    std::vector<const Function*> live_fns;
    live_fns.reserve(functions.size() + unit.m_Module.m_SynthesizedMethods.size());
    for (const auto& f : functions) {
      if (fn_kept(f)) {
        live_fns.push_back(&f);
      }
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods) {
      if (fn_kept(*fp)) {
        live_fns.push_back(fp.get());
      }
    }
    if (reach && index != 0 && live_fns.empty() && !has_static) {
      continue;
    }
    // D36: round the unit size up to a whole number of buckets.
    const size_t bytes = unit.m_Source->m_Text.size();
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
                    unit.m_Module.m_SynthesizedMethods.empty()) ||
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
