#include "partition/InstanceShards.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceOrigins.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "support/Fingerprint.hpp"

namespace Agni {

// PF1.a (P-008): the nominal types `t` names, so a CGU's key folds their
// transitive layout (a private struct in `ArrayList<S>` changes the clone's
// code).
void CollectNamedTypes(const Type& t, std::set<std::string>& out) {
  if (t.m_Form == Type::Form::Named) {
    out.insert(t.m_Name.Str());
  }
  if (t.m_Element) {
    CollectNamedTypes(*t.m_Element, out);
  }
  if (t.m_Error) {
    CollectNamedTypes(*t.m_Error, out);
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      CollectNamedTypes(p, out);
    }
  }
}
// Phase 3A: deterministic ordering & deduplication for per-function generic
// providers.
void SortUniqueGenericProviders(
    std::vector<std::pair<size_t, const Function*>>& list) {
  std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return a.second->m_LinkName < b.second->m_LinkName;
  });
  list.erase(std::unique(list.begin(), list.end(),
                         [](const auto& a, const auto& b) {
                           return a.first == b.first &&
                                  a.second->m_LinkName == b.second->m_LinkName;
                         }),
             list.end());
}

namespace {
// P2 b7 (D-P2.52): the instances one owner CGU holds before the shard count
// doubles.
constexpr size_t kInstancesPerBucket = 128;
// Phase 7B: finer-grained `-O2` sharding for user-dependent `<instances>` CGUs
// so editing one user type or function only re-optimizes a small shard instead
// of 128+ functions.
constexpr size_t kO2UserInstancesPerBucket = 32;

void EmitInstanceShard(const Instantiator& instantiator, Partition& result,
                       std::vector<size_t>& members, size_t bucket,
                       size_t buckets, bool std_shard) {
  std::sort(members.begin(), members.end(), [&](size_t a, size_t b) {
    return result.instances[a]->m_LinkName < result.instances[b]->m_LinkName;
  });
  Cgu cgu;
  cgu.bucket = bucket;
  cgu.buckets = buckets;
  cgu.instances = true;
  cgu.std_instances = std_shard;
  std::set<size_t> providers;
  std::set<std::string> layout_types;
  for (size_t i : members) {
    cgu.fns.push_back({result.instance_units[i], result.instances[i].get()});
    providers.insert(result.instance_units[i]);
    if (i < instantiator.templates_.size() && instantiator.templates_[i]) {
      cgu.generic_providers.emplace_back(result.instance_units[i],
                                         instantiator.templates_[i]);
    }
    providers.insert(instantiator.callee_units_[i].begin(),
                     instantiator.callee_units_[i].end());
    for (const auto& argument : instantiator.args_of_[i]) {
      CollectNamedTypes(argument, layout_types);
    }
  }
  SortUniqueGenericProviders(cgu.generic_providers);
  // The lowest declaring unit names the shard (metadata, the key's own-unit
  // input); every other declaring or callee unit is a provider, so any of their
  // edits rebuilds it.
  cgu.unit = result.instance_units[members.front()];
  for (size_t i : members) {
    cgu.unit = std::min(cgu.unit, result.instance_units[i]);
  }
  providers.erase(cgu.unit);
  cgu.providers.assign(providers.begin(), providers.end());
  cgu.layout_types.assign(layout_types.begin(), layout_types.end());
  result.instances_placed += members.size();
  result.cgus.push_back(std::move(cgu));
}

}  // namespace

// P2 b7 (D-P2.49) + Phase 7B: the instance CGUs, appended after the unit CGUs.
// 1. Pure `shipped_std` instances are grouped canonically by
// `(declaring_module, type_args)` into
//    dedicated `<std-instances>` CGUs eligible for global `AGNI_STD_CACHE`
//    sharing across unrelated projects and completely isolated from user-code
//    edits.
// 2. Remaining (user-dependent) instances are placed in shard `fnv(link_name) %
// B` of the
//    user instances (`B * per_bucket >= count`, with finer `-O2` sharding of
//    32/bucket vs 128 at O0/O1 so `-O2` edits re-optimize only the tiny
//    affected shard).
void AssignInstanceShards(const Program& program,
                          const Instantiator& instantiator, Partition& result) {
  const size_t count = result.instances.size();
  if (count == 0) {
    return;
  }
  const std::vector<bool> pure_std =
      ClassifyStandardInstances(program, instantiator, result);
  std::map<std::string, std::vector<size_t>> std_groups;
  std::vector<size_t> user_indices;
  user_indices.reserve(count);
  auto owner_type_key = [](const Function* t) -> std::string {
    if (!t) {
      return {};
    }
    std::string_view raw;
    if (!t->m_DestructorTarget.empty()) {
      raw = t->m_DestructorTarget;
    } else if (t->m_MethodType && !t->m_MethodType->m_Name.Empty()) {
      raw = t->m_MethodType->m_Name.Str();
    } else {
      raw = t->m_Name;
      if (const auto dot = raw.find('.'); dot != std::string_view::npos) {
        raw = raw.substr(0, dot);
      }
    }
    if (const auto lt = raw.find('<'); lt != std::string_view::npos) {
      raw = raw.substr(0, lt);
    }
    if (const auto last_dot = raw.rfind('.');
        last_dot != std::string_view::npos) {
      raw = raw.substr(last_dot + 1);
    }
    return std::string(raw);
  };
  for (size_t i = 0; i < count; ++i) {
    if (pure_std[i]) {
      const auto& mod_name =
          program.m_Units[result.instance_units[i]]->m_Module.m_Name;
      const Function* tmpl = i < instantiator.templates_.size()
                                 ? instantiator.templates_[i]
                                 : nullptr;
      const size_t owner_arity = tmpl ? tmpl->m_OwnerGenerics : 0;
      std::string group_key;
      if (owner_arity > 0 && i < instantiator.args_of_.size() &&
          instantiator.args_of_[i].size() >= owner_arity) {
        std::vector<Type> owner_args(
            instantiator.args_of_[i].begin(),
            instantiator.args_of_[i].begin() +
                static_cast<std::ptrdiff_t>(owner_arity));
        const std::string owner_name = owner_type_key(tmpl);
        std::string stem = mod_name;
        if (!owner_name.empty()) {
          stem.push_back('.');
          stem += owner_name;
        }
        group_key = InstanceLinkName(stem, owner_args);
      } else {
        group_key = mod_name + "$free";
      }
      std_groups[std::move(group_key)].push_back(i);
    } else {
      user_indices.push_back(i);
    }
  }
  const size_t std_buckets = std_groups.size();
  size_t std_ordinal = 0;
  for (auto& [_, members] : std_groups) {
    EmitInstanceShard(instantiator, result, members, std_ordinal++, std_buckets,
                      true);
  }
  if (user_indices.empty()) {
    return;
  }
  const size_t per_bucket = result.cross_unit_inline ? kO2UserInstancesPerBucket
                                                     : kInstancesPerBucket;
  size_t buckets = 1;
  while (buckets * per_bucket < user_indices.size()) {
    buckets *= 2;
  }
  std::vector<std::vector<size_t>> split(buckets);
  for (const size_t i : user_indices) {
    split[static_cast<size_t>(FnvPair(result.instances[i]->m_LinkName).first %
                              buckets)]
        .push_back(i);
  }
  for (size_t bucket = 0; bucket < buckets; ++bucket) {
    auto& members = split[bucket];
    if (members.empty()) {
      continue;
    }
    EmitInstanceShard(instantiator, result, members, bucket, buckets, false);
  }
}

}  // namespace Agni
