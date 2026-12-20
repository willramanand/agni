#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/TypeEncoding.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/InstancePlan.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Memo.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"

namespace Agni {

bool CapturePartitionMemo(const Program& program, const Partition& result,
                          const ReachablePlan& plan, PartitionMemo& memo) {
  memo.instances_owned = result.instances_owned;
  memo.cross_unit_inline = result.cross_unit_inline;
  memo.reachability_pruned = result.reachability_pruned;
  memo.instances_placed = result.instances_placed;

  memo.exported_fns.clear();
  memo.exported_fns.reserve(result.exported.size());
  for (const Function* fn : result.exported) {
    if (fn && !fn->m_LinkName.empty()) {
      memo.exported_fns.emplace_back(fn->m_LinkName);
    }
  }
  std::sort(memo.exported_fns.begin(), memo.exported_fns.end());

  memo.reached_extern_functions.clear();
  memo.reached_extern_functions.reserve(result.reached_extern_functions.size());
  for (const auto& [u, fn] : result.reached_extern_functions) {
    if (!fn || fn->m_LinkName.empty() || u >= program.m_Units.size()) {
      return false;
    }
    memo.reached_extern_functions.push_back(
        {static_cast<uint32_t>(u), fn->m_LinkName});
  }

  memo.reached_extern_globals.clear();
  memo.reached_extern_globals.reserve(result.reached_extern_globals.size());
  for (const auto& [u, g] : result.reached_extern_globals) {
    if (!g || u >= program.m_Units.size()) {
      return false;
    }
    const std::string name = g->m_LinkName.empty() ? g->m_Name : g->m_LinkName;
    if (name.empty()) {
      return false;
    }
    memo.reached_extern_globals.push_back({static_cast<uint32_t>(u), name});
  }

  memo.const_for_fns.clear();
  {
    std::unordered_map<const Function*, size_t> expanded_unit_of;
    for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
      if (i < result.expanded_units.size()) {
        expanded_unit_of.emplace(result.expanded_functions[i].get(),
                                 result.expanded_units[i]);
      }
    }
    for (const auto& [orig, exp] : plan.reach.expanded_non_generic) {
      if (!orig || !exp || orig->m_LinkName.empty()) {
        continue;
      }
      const auto uit = expanded_unit_of.find(exp);
      if (uit == expanded_unit_of.end()) {
        continue;
      }
      memo.const_for_fns.push_back(
          {static_cast<uint32_t>(uit->second), orig->m_LinkName});
    }
    std::sort(memo.const_for_fns.begin(), memo.const_for_fns.end(),
              [](const MemoFnRef& a, const MemoFnRef& b) {
                if (a.unit != b.unit) {
                  return a.unit < b.unit;
                }
                return a.link_name < b.link_name;
              });
  }

  const Instantiator* inst = plan.instantiator.get();
  if (!result.instances.empty() && !inst) {
    return false;
  }

  std::unordered_map<const Function*, uint32_t> inst_index_of;
  inst_index_of.reserve(result.instances.size());
  memo.instances.clear();
  memo.instances.reserve(result.instances.size());
  for (size_t i = 0; i < result.instances.size(); ++i) {
    const auto& fn = result.instances[i];
    if (!fn || !inst || i >= result.instance_units.size() ||
        i >= inst->templates_.size() || i >= inst->args_of_.size() ||
        !inst->templates_[i]) {
      return false;
    }
    inst_index_of.emplace(fn.get(), static_cast<uint32_t>(i));
    MemoInstanceSpec spec;
    spec.unit = static_cast<uint32_t>(result.instance_units[i]);
    spec.is_async_poll = fn->m_AsyncBody != nullptr;
    spec.template_link_name = inst->templates_[i]->m_LinkName;
    spec.link_name = fn->m_LinkName;
    spec.encoded_args.reserve(inst->args_of_[i].size());
    for (const auto& arg : inst->args_of_[i]) {
      auto enc = EncodeMemoType(program, arg);
      if (enc.empty()) {
        return false;
      }
      spec.encoded_args.push_back(std::move(enc));
    }
    if (i < result.instance_layout_types.size()) {
      spec.layout_types = result.instance_layout_types[i];
    }
    memo.instances.push_back(std::move(spec));
  }

  memo.cgus.clear();
  memo.cgus.reserve(result.cgus.size());
  for (const auto& cgu : result.cgus) {
    MemoCguSpec mc;
    mc.unit = static_cast<uint32_t>(cgu.unit);
    mc.bucket = static_cast<uint32_t>(cgu.bucket);
    mc.buckets = static_cast<uint32_t>(cgu.buckets);
    mc.entry = cgu.entry;
    mc.whole_program = cgu.whole_program;
    mc.statics = cgu.statics;
    mc.instances = cgu.instances;
    mc.std_instances = cgu.std_instances;
    for (const auto& cf : cgu.fns) {
      if (!cf.function || cf.function->m_LinkName.empty()) {
        return false;
      }
      if (cf.function->m_Instance) {
        const auto it = inst_index_of.find(cf.function);
        if (it == inst_index_of.end()) {
          return false;
        }
        mc.placed_instances.push_back(it->second);
      } else {
        mc.non_generic_fns.push_back(
            {static_cast<uint32_t>(cf.unit), cf.function->m_LinkName});
      }
    }
    mc.providers.reserve(cgu.providers.size());
    for (const size_t pv : cgu.providers) {
      mc.providers.push_back(static_cast<uint32_t>(pv));
    }
    mc.generic_providers.reserve(cgu.generic_providers.size());
    for (const auto& [gu, tmpl] : cgu.generic_providers) {
      if (!tmpl || tmpl->m_LinkName.empty()) {
        return false;
      }
      mc.generic_providers.push_back(
          {static_cast<uint32_t>(gu), tmpl->m_LinkName});
    }
    mc.layout_types = cgu.layout_types;
    memo.cgus.push_back(std::move(mc));
  }
  return true;
}

}  // namespace Agni
