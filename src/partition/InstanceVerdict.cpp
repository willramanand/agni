#include "partition/InstanceVerdict.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "base/Digest.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/VerdictDependencies.hpp"
#include "partition/VerdictInputs.hpp"

namespace Agni {

InstanceVerdicts EvaluateInstanceVerdicts(
    const Program& program, const Instantiator& inst, const Partition& result,
    const Digest& secret, const Digest& slot_key,
    const InstanceVerdictCache* previous) {
  const size_t n = result.instances.size();
  InstanceVerdicts decision(n);
  auto& stats = decision.stats;
  stats.cache_loaded = previous != nullptr;
  std::unordered_map<std::string_view, const InstanceVerdictEntry*> prev_by_id;
  if (previous) {
    prev_by_id.reserve(previous->entries.size());
    for (const auto& entry : previous->entries) {
      prev_by_id.emplace(entry.instance_id, &entry);
    }
  }

  auto key_inputs = BuildVerdictInputs(program, inst, result, slot_key);
  const auto final_keys = ComputeVerdictKeys(secret, key_inputs, inst.callees_);

  InstanceVerdictCache next_cache;
  next_cache.slot_key = slot_key;
  next_cache.entries.reserve(n);

  for (size_t i = 0; i < n; ++i) {
    const auto& ki = key_inputs[i];
    InstanceVerdictEntry entry;
    entry.instance_id = ki.instance_id;
    entry.verdict_key = final_keys[i];
    entry.template_digest = ki.template_digest;
    entry.substitution_digest = ki.substitution_digest;
    entry.layout_digest = ki.layout_digest;
    entry.impl_digest = ki.impl_digest;
    entry.const_digest = ki.const_digest;
    entry.receiver_result_digest = ki.receiver_result_digest;
    entry.passed = true;
    entry.is_async = result.instances[i]->m_AsyncFunction ||
                     result.instances[i]->m_AsyncBody != nullptr;
    entry.dep_keys = ki.dep_keys;

    if (const auto pit = prev_by_id.find(entry.instance_id);
        pit == prev_by_id.end()) {
      ++stats.new_count;
      decision.need_recheck[i] = 1;
      decision.labels[i] = "new";
    } else {
      const auto& prev = *pit->second;
      if (prev.passed && DigestEqual(prev.verdict_key, entry.verdict_key)) {
        ++stats.reused_count;
        decision.need_recheck[i] = 0;
        decision.labels[i] = "reused";
      } else {
        ++stats.invalidated_count;
        decision.need_recheck[i] = 1;
        std::string_view reason = "dependency";
        if (!DigestEqual(prev.template_digest, entry.template_digest)) {
          ++stats.inv_template;
          reason = "template";
        } else if (!DigestEqual(prev.substitution_digest,
                                entry.substitution_digest)) {
          ++stats.inv_substitution;
          reason = "substitution";
        } else if (!DigestEqual(prev.layout_digest, entry.layout_digest)) {
          ++stats.inv_layout;
          reason = "layout";
        } else if (!DigestEqual(prev.impl_digest, entry.impl_digest)) {
          ++stats.inv_impl;
          reason = "impl";
        } else if (!DigestEqual(prev.const_digest, entry.const_digest)) {
          ++stats.inv_const;
          reason = "const";
        } else if (!DigestEqual(prev.receiver_result_digest,
                                entry.receiver_result_digest)) {
          ++stats.inv_receiver_result;
          reason = "receiver_result";
        } else {
          ++stats.inv_dependency;
          reason = "dependency";
        }
        decision.labels[i] = "invalidated:" + std::string(reason);
      }
    }
    next_cache.entries.push_back(std::move(entry));
  }

  // Keep only the current build's entries.
  decision.next = std::move(next_cache);
  return decision;
}

}  // namespace Agni
