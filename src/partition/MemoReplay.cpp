#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <ratio>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/CodegenUnits.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Memo.hpp"
#include "partition/MemoTemplate.hpp"
#include "partition/MemoWorkers.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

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
      starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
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

// Index only the units referenced by replay. Link names must resolve to
// the exact declaring unit in the memo, including synthesized async polls.
class TemplateLookup {
 public:
  TemplateLookup(const Program& program, size_t count)
      : program_(program), indexed_(program.m_Units.size(), 0) {
    by_link_.reserve(count + 16);
  }
  const Function* Find(size_t u, std::string_view link_name) {
    if (u >= indexed_.size()) {
      return nullptr;
    }
    if (!indexed_[u]) {
      indexed_[u] = 1;
      const auto& mod = program_.m_Units[u]->m_Module;
      for (const auto& f : mod.m_Functions) {
        if (!f.m_Generics.empty()) {
          by_link_.emplace(f.m_LinkName, std::pair{u, &f});
        }
      }
      for (const auto& fp : mod.m_SynthesizedMethods) {
        if (!fp->m_Generics.empty()) {
          by_link_.emplace(fp->m_LinkName, std::pair{u, fp.get()});
          if (fp->m_AsyncPoll) {
            by_link_.emplace(fp->m_AsyncPoll->m_LinkName,
                             std::pair{u, fp->m_AsyncPoll});
          }
        }
      }
    }
    const auto it = by_link_.find(link_name);
    return (it != by_link_.end() && it->second.first == u) ? it->second.second
                                                           : nullptr;
  }

 private:
  const Program& program_;
  std::vector<uint8_t> indexed_;
  std::unordered_map<std::string_view, std::pair<size_t, const Function*>>
      by_link_;
};

bool RestoreDeclarations(const Program& program, const PartitionMemo& memo,
                         Partition& result) {
  const size_t n_units = program.m_Units.size();
  for (const auto& name : memo.exported_fns) {
    const auto fit = result.functions.find(name);
    if (fit == result.functions.end()) {
      return false;
    }
    result.exported.insert(fit->second);
  }

  result.reached_extern_functions.reserve(memo.reached_extern_functions.size());
  for (const auto& ref : memo.reached_extern_functions) {
    if (ref.unit >= n_units) {
      return false;
    }
    const Function* found = nullptr;
    for (const auto& f : program.m_Units[ref.unit]->m_Module.m_Functions) {
      if (f.m_CAbi == Function::CAbi::Extern && f.m_LinkName == ref.link_name) {
        found = &f;
        break;
      }
    }
    if (!found) {
      return false;
    }
    result.reached_extern_functions.emplace_back(ref.unit, found);
  }

  result.reached_extern_globals.reserve(memo.reached_extern_globals.size());
  for (const auto& ref : memo.reached_extern_globals) {
    if (ref.unit >= n_units) {
      return false;
    }
    const GlobalDeclaration* found = nullptr;
    for (const auto& g : program.m_Units[ref.unit]->m_Module.m_Globals) {
      if (g.m_CExtern &&
          (g.m_LinkName.empty() ? g.m_Name : g.m_LinkName) == ref.link_name) {
        found = &g;
        break;
      }
    }
    if (!found) {
      return false;
    }
    result.reached_extern_globals.emplace_back(ref.unit, found);
  }

  return true;
}

bool RestoreUnits(const Program& program, const PartitionMemo& memo,
                  Partition& result, TemplateLookup& templates) {
  const size_t n_units = program.m_Units.size();
  if (result.cross_unit_inline) {
    result.unit_buckets.assign(n_units, 1);
    result.unit_origins.resize(n_units, CopyOrigin::kRoot);
    for (size_t u = 0; u < n_units; ++u) {
      const auto& unit = *program.m_Units[u];
      result.unit_origins[u] = unit.m_ShippedStd ? CopyOrigin::kStandard
                               : SamePackage(unit, *program.m_Units[0])
                                   ? CopyOrigin::kRoot
                                   : CopyOrigin::kDependency;
    }

    IndexPlacedInstances(result);
  }

  result.cgus.reserve(memo.cgus.size());
  for (const auto& mc : memo.cgus) {
    if (n_units > 0 && mc.unit >= n_units) {
      return false;
    }
    Cgu cgu;
    cgu.unit = mc.unit;
    cgu.bucket = mc.bucket;
    cgu.buckets = mc.buckets;
    cgu.entry = mc.entry;
    cgu.whole_program = mc.whole_program;
    cgu.statics = mc.statics;
    cgu.instances = mc.instances;
    cgu.std_instances = mc.std_instances;
    if (result.cross_unit_inline && !cgu.instances &&
        cgu.unit < result.unit_buckets.size()) {
      result.unit_buckets[cgu.unit] = std::max<size_t>(1, mc.buckets);
    }
    cgu.fns.reserve(mc.non_generic_fns.size() + mc.placed_instances.size());
    for (const auto& fn_ref : mc.non_generic_fns) {
      if (fn_ref.unit >= n_units) {
        return false;
      }
      const auto fit = result.functions.find(fn_ref.link_name);
      if (fit == result.functions.end()) {
        return false;
      }
      cgu.fns.push_back({fn_ref.unit, fit->second});
    }
    for (const uint32_t idx : mc.placed_instances) {
      if (idx >= result.instances.size()) {
        return false;
      }
      cgu.fns.push_back(
          {result.instance_units[idx], result.instances[idx].get()});
    }
    cgu.providers.reserve(mc.providers.size());
    for (const uint32_t p : mc.providers) {
      if (p >= n_units) {
        return false;
      }
      cgu.providers.push_back(p);
    }
    cgu.generic_providers.reserve(mc.generic_providers.size());
    for (const auto& gp : mc.generic_providers) {
      const Function* tmpl = templates.Find(gp.unit, gp.link_name);
      if (!tmpl) {
        return false;
      }
      cgu.generic_providers.emplace_back(gp.unit, tmpl);
    }
    cgu.layout_types = mc.layout_types;
    result.cgus.push_back(std::move(cgu));
  }

  result.instances_placed = static_cast<size_t>(memo.instances_placed);
  result.reachability_pruned = memo.reachability_pruned;
  result.instance_verdict_hits = result.instances.size();
  result.instance_verdict_misses = 0;

  return true;
}

// Resolve arguments and stage body work on the caller thread. The async
// constructor creates its poll eagerly, preserving the recorded index.
struct ReplayPreparation {
  std::unordered_map<const Function*, MemoTemplate> tmpl_meta;
  std::unordered_map<const void*, std::unordered_set<std::string_view>>
      warmed_single;
  std::unordered_map<std::string_view, Type> decoded_arg_cache;
  double decode_ms = 0.0, create_ms = 0.0;

  bool Prepare(Program& program, const PartitionMemo& memo, Partition& result,
               TemplateLookup& templates, Instantiator& instantiator,
               InstanceCounters counters, MemoBodyJobs& jobs, bool trace_mat) {
    const size_t k = memo.instances.size();
    const size_t n_units = program.m_Units.size();
    auto get_tmpl_meta = [&](const Function& tmpl) -> const MemoTemplate& {
      if (const auto it = tmpl_meta.find(&tmpl); it != tmpl_meta.end()) {
        return it->second;
      }
      return tmpl_meta.emplace(&tmpl, AnalyzeMemoTemplate(instantiator, tmpl))
          .first->second;
    };
    size_t user_work = 0, std_work = 0;
    for (size_t i = 0; i < k; ++i) {
      const auto& spec = memo.instances[i];
      if (spec.unit >= n_units) {
        return false;
      }
      result.instance_layout_types[i] = spec.layout_types;
      if (spec.is_async_poll) {
        if (result.instances.size() <= i || !result.instances[i] ||
            result.instances[i]->m_LinkName != spec.link_name) {
          return false;
        }
        continue;
      }
      const auto dt0 = trace_mat ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
      const Function* tmpl = templates.Find(spec.unit, spec.template_link_name);
      if (!tmpl || tmpl->m_Generics.size() != spec.encoded_args.size()) {
        return false;
      }
      std::vector<Type> args;
      args.reserve(spec.encoded_args.size());
      for (const auto& enc : spec.encoded_args) {
        if (const auto cit = decoded_arg_cache.find(enc);
            cit != decoded_arg_cache.end()) {
          args.push_back(cit->second);
          continue;
        }
        auto decoded = DecodeMemoType(program, enc);
        if (!decoded) {
          return false;
        }
        decoded_arg_cache.emplace(enc, *decoded);
        args.push_back(std::move(*decoded));
      }
      const auto dt1 = trace_mat ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
      if (tmpl->m_AsyncFunction) {
        const auto created = instantiator.CreateMemoized(
            tmpl, std::move(args), spec.unit, spec.link_name);
        if (!created || *created != i) {
          return false;
        }
      } else {
        if (program.m_Units[spec.unit]->m_ShippedStd) {
          ++std_work;
        } else {
          ++user_work;
        }
        const auto& meta = get_tmpl_meta(*tmpl);
        if (meta.parallel && !meta.param_types.empty()) {
          instantiator.PrewarmMemoTypes(*tmpl, args, spec.unit,
                                        meta.param_types, spec.encoded_args,
                                        warmed_single);
          if (instantiator.Bailed()) {
            return false;
          }
        }
        result.instances.push_back(nullptr);
        result.instance_units.push_back(spec.unit);
        auto& dst = meta.parallel ? jobs.parallel : jobs.serial;
        dst.push_back({i, tmpl, std::move(args), spec.unit, spec.link_name,
                       meta.next_sym});
      }
      const auto dt2 = trace_mat ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
      if (trace_mat) {
        decode_ms +=
            std::chrono::duration<double, std::milli>(dt1 - dt0).count();
        create_ms +=
            std::chrono::duration<double, std::milli>(dt2 - dt1).count();
      }
    }
    counters.RecordReplay(user_work, std_work);

    return result.instances.size() == k;
  }
};
}  // namespace

bool MaterializePartitionMemo(Program& program, const PartitionMemo& memo,
                              Partition& result, InstanceCounters counters) {
  const size_t n_units = program.m_Units.size();
  if (memo.unit_placements.size() != n_units ||
      memo.instances_owned != result.instances_owned ||
      memo.cross_unit_inline != result.cross_unit_inline) {
    return false;
  }

  TemplateLookup templates(program, memo.instances.size());
  if (!RestoreDeclarations(program, memo, result)) {
    return false;
  }
  bool materialized = false;
  auto run_materialize = [&] {
    AstArenaScope arena_scope(EnsureArena(result).get());
    Instantiator instantiator(program, result, counters,
                              Instantiator::Mode::kReplay);
    for (const auto& inst : memo.instances) {
      if (inst.is_async_poll) {
        instantiator.SetHasGenericFrames(true);
        break;
      }
    }

    for (const auto& ref : memo.const_for_fns) {
      if (ref.unit >= n_units) {
        return;
      }
      const auto fit = result.functions.find(ref.link_name);
      if (fit == result.functions.end() || !fit->second->m_Body) {
        return;
      }
      const Function* orig = fit->second;
      const Function* exp = instantiator.ExpandConcrete(*orig, ref.unit);
      if (instantiator.Bailed()) {
        return;
      }
      if (result.exported.contains(orig)) {
        result.exported.insert(exp);
      }
      result.functions[exp->m_LinkName] = exp;
      if (result.cross_unit_inline) {
        result.function_units.emplace(exp, ref.unit);
      }
    }

    const auto trace_env =
        TryEnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO");
    const bool trace_mat = trace_env && *trace_env == "1";
    const size_t k = memo.instances.size();
    const auto mt0 = trace_mat ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    result.instances.reserve(k);
    result.instance_units.reserve(k);
    result.instance_layout_types.resize(k);
    MemoBodyJobs jobs;
    jobs.parallel.reserve(k);

    ReplayPreparation prep;
    if (!prep.Prepare(program, memo, result, templates, instantiator, counters,
                      jobs, trace_mat)) {
      return;
    }
    const auto mt1 = trace_mat ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    const size_t par_workers =
        jobs.RunParallel(program, result, instantiator, trace_mat);
    if (instantiator.Bailed()) {
      return;
    }
    const auto mt_par = trace_mat ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
    jobs.RunSerial(result, instantiator);
    if (instantiator.Bailed()) {
      return;
    }
    const auto mt_ser = trace_mat ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
    instantiator.FinishFrameLayouts();
    result.functions.reserve(result.functions.size() + result.instances.size());
    for (const auto& f : result.instances) {
      result.functions.emplace(f->m_LinkName, f.get());
    }
    const auto mt2 = trace_mat ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    if (trace_mat) {
      prep.create_ms +=
          std::chrono::duration<double, std::milli>(mt2 - mt1).count();
    }

    if (!RestoreUnits(program, memo, result, templates)) {
      return;
    }
    const auto mt3 = trace_mat ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    if (trace_mat) {
      auto ms = [](auto a, auto b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
      };
      std::cerr << "[partition-memo-mat] init=" << ms(mt0, mt0)
                << " decode=" << prep.decode_ms << " create=" << prep.create_ms
                << " par_ms=" << ms(mt1, mt_par)
                << " ser_ms=" << ms(mt_par, mt_ser)
                << " fn_map=" << ms(mt_ser, mt2) << " cgus=" << ms(mt2, mt3)
                << " par=" << jobs.parallel.size()
                << " ser=" << jobs.serial.size() << " workers=" << par_workers
                << "\n";
    }
    materialized = true;
  };

  if (program.m_Units.empty()) {
    run_materialize();
  } else {
    MergeDiagnosticsGuard guard(*program.m_Units[0]->m_Source, program.m_Units);
    run_materialize();
  }
  return materialized;
}

}  // namespace Agni
