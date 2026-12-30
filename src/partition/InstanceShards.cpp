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

namespace Agni
{

// PF1.a (P-008): the nominal types `t` names, so a CGU's key folds their
// transitive layout (a private struct in `ArrayList<S>` changes the clone's
// code).
void CollectNamedTypes(const Type& t, std::set<std::string>& out)
{
    if (t.m_Form == Type::Form::Named)
    {
        out.insert(t.m_Name.Str());
    }
    if (t.m_Element)
    {
        CollectNamedTypes(*t.m_Element, out);
    }
    if (t.m_Error)
    {
        CollectNamedTypes(*t.m_Error, out);
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            CollectNamedTypes(p, out);
        }
    }
}
// Phase 3A: deterministic ordering & deduplication for per-function generic
// providers.
void SortUniqueGenericProviders(std::vector<std::pair<size_t, const Function*>>& providers)
{
    std::sort(providers.begin(), providers.end(),
              [](const auto& a, const auto& b)
              {
                  if (a.first != b.first)
                  {
                      return a.first < b.first;
                  }
                  return a.second->m_LinkName < b.second->m_LinkName;
              });
    providers.erase(std::unique(providers.begin(), providers.end(),
                                [](const auto& a, const auto& b)
                                {
                                    return a.first == b.first && a.second->m_LinkName == b.second->m_LinkName;
                                }),
                    providers.end());
}

namespace
{
// P2 b7 (D-P2.52): the instances one owner CGU holds before the shard count
// doubles.
constexpr size_t k_InstancesPerBucket = 128;
// Phase 7B: finer-grained `-O2` sharding for user-dependent `<instances>` CGUs
// so editing one user type or function only re-optimizes a small shard instead
// of 128+ functions.
constexpr size_t k_O2UserInstancesPerBucket = 32;

void EmitInstanceShard(const Instantiator& instantiator, Partition& result, std::vector<size_t>& members, size_t bucket,
                       size_t buckets, bool stdShard)
{
    std::sort(members.begin(), members.end(),
              [&](size_t a, size_t b)
              {
                  return result.m_Instances[a]->m_LinkName < result.m_Instances[b]->m_LinkName;
              });
    Cgu cgu;
    cgu.m_Bucket = bucket;
    cgu.m_Buckets = buckets;
    cgu.m_Instances = true;
    cgu.m_StdInstances = stdShard;
    std::set<size_t> providers;
    std::set<std::string> layoutTypes;
    for (const size_t k_I : members)
    {
        cgu.m_Fns.push_back({result.m_InstanceUnits[k_I], result.m_Instances[k_I].get()});
        providers.insert(result.m_InstanceUnits[k_I]);
        if (k_I < instantiator.m_Templates.size() && instantiator.m_Templates[k_I])
        {
            cgu.m_GenericProviders.emplace_back(result.m_InstanceUnits[k_I], instantiator.m_Templates[k_I]);
        }
        providers.insert(instantiator.m_CalleeUnits[k_I].begin(), instantiator.m_CalleeUnits[k_I].end());
        for (const auto& argument : instantiator.m_ArgsOf[k_I])
        {
            CollectNamedTypes(argument, layoutTypes);
        }
    }
    SortUniqueGenericProviders(cgu.m_GenericProviders);
    // The lowest declaring unit names the shard (metadata, the key's own-unit
    // input); every other declaring or callee unit is a provider, so any of their
    // edits rebuilds it.
    cgu.m_Unit = result.m_InstanceUnits[members.front()];
    for (const size_t k_I : members)
    {
        cgu.m_Unit = std::min(cgu.m_Unit, result.m_InstanceUnits[k_I]);
    }
    providers.erase(cgu.m_Unit);
    cgu.m_Providers.assign(providers.begin(), providers.end());
    cgu.m_LayoutTypes.assign(layoutTypes.begin(), layoutTypes.end());
    result.m_InstancesPlaced += members.size();
    result.m_Cgus.push_back(std::move(cgu));
}

} // namespace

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
void AssignInstanceShards(const Program& program, const Instantiator& instantiator, Partition& result)
{
    const size_t k_Count = result.m_Instances.size();
    if (k_Count == 0)
    {
        return;
    }
    const std::vector<bool> k_PureStd = ClassifyStandardInstances(program, instantiator, result);
    std::map<std::string, std::vector<size_t>> stdGroups;
    std::vector<size_t> userIndices;
    userIndices.reserve(k_Count);
    const auto k_OwnerTypeKey = [](const Function* t) -> std::string
    {
        if (!t)
        {
            return {};
        }
        std::string_view raw;
        if (!t->m_DestructorTarget.empty())
        {
            raw = t->m_DestructorTarget;
        }
        else if (t->m_MethodType && !t->m_MethodType->m_Name.Empty())
        {
            raw = t->m_MethodType->m_Name.Str();
        }
        else
        {
            raw = t->m_Name;
            if (const auto k_Dot = raw.find('.'); k_Dot != std::string_view::npos)
            {
                raw = raw.substr(0, k_Dot);
            }
        }
        if (const auto k_Lt = raw.find('<'); k_Lt != std::string_view::npos)
        {
            raw = raw.substr(0, k_Lt);
        }
        if (const auto k_LastDot = raw.rfind('.'); k_LastDot != std::string_view::npos)
        {
            raw = raw.substr(k_LastDot + 1);
        }
        return std::string(raw);
    };
    for (size_t i = 0; i < k_Count; ++i)
    {
        if (k_PureStd[i])
        {
            const auto& modName = program.m_Units[result.m_InstanceUnits[i]]->m_Module.m_Name;
            const Function* tmpl = i < instantiator.m_Templates.size() ? instantiator.m_Templates[i] : nullptr;
            const size_t k_OwnerArity = tmpl ? tmpl->m_OwnerGenerics : 0;
            std::string groupKey;
            if (k_OwnerArity > 0 && i < instantiator.m_ArgsOf.size() && instantiator.m_ArgsOf[i].size() >= k_OwnerArity)
            {
                const std::vector<Type> k_OwnerArgs(instantiator.m_ArgsOf[i].begin(),
                                                    instantiator.m_ArgsOf[i].begin() +
                                                        static_cast<std::ptrdiff_t>(k_OwnerArity));
                const std::string k_OwnerName = k_OwnerTypeKey(tmpl);
                std::string stem = modName;
                if (!k_OwnerName.empty())
                {
                    stem.push_back('.');
                    stem += k_OwnerName;
                }
                groupKey = InstanceLinkName(stem, k_OwnerArgs);
            }
            else
            {
                groupKey = modName + "$free";
            }
            stdGroups[std::move(groupKey)].push_back(i);
        }
        else
        {
            userIndices.push_back(i);
        }
    }
    // At -O2 (`CrossUnitInline`), split large pure-std instance groups (>64 members)
    // deterministically so a single giant `<std-instances>` shard (e.g. `std.fmt$free`)
    // never stalls parallel O2 codegen on one core.
    constexpr size_t k_O2StdInstancesPerBucket = 64;
    size_t totalStdShards = 0;
    for (const auto& [k_GroupKey, k_Members] : stdGroups)
    {
        (void)k_GroupKey;
        if (result.m_CrossUnitInline && k_Members.size() > k_O2StdInstancesPerBucket)
        {
            totalStdShards += (k_Members.size() + k_O2StdInstancesPerBucket - 1) / k_O2StdInstancesPerBucket;
        }
        else
        {
            ++totalStdShards;
        }
    }
    size_t stdOrdinal = 0;
    for (auto& [k_GroupKey, members] : stdGroups)
    {
        (void)k_GroupKey;
        if (result.m_CrossUnitInline && members.size() > k_O2StdInstancesPerBucket)
        {
            std::sort(members.begin(), members.end(),
                      [&](size_t a, size_t b)
                      {
                          return result.m_Instances[a]->m_LinkName < result.m_Instances[b]->m_LinkName;
                      });
            for (size_t off = 0; off < members.size(); off += k_O2StdInstancesPerBucket)
            {
                const size_t k_End = std::min(members.size(), off + k_O2StdInstancesPerBucket);
                std::vector<size_t> chunk(members.begin() + static_cast<std::ptrdiff_t>(off),
                                          members.begin() + static_cast<std::ptrdiff_t>(k_End));
                EmitInstanceShard(instantiator, result, chunk, stdOrdinal++, totalStdShards, true);
            }
        }
        else
        {
            EmitInstanceShard(instantiator, result, members, stdOrdinal++, totalStdShards, true);
        }
    }
    if (userIndices.empty())
    {
        return;
    }
    const size_t k_PerBucket = result.m_CrossUnitInline ? k_O2UserInstancesPerBucket : k_InstancesPerBucket;
    size_t buckets = 1;
    while (buckets * k_PerBucket < userIndices.size())
    {
        buckets *= 2;
    }
    std::vector<std::vector<size_t>> split(buckets);
    for (const size_t k_I : userIndices)
    {
        split[static_cast<size_t>(FnvPair(result.m_Instances[k_I]->m_LinkName).first % buckets)].push_back(k_I);
    }
    for (size_t bucket = 0; bucket < buckets; ++bucket)
    {
        auto& members = split[bucket];
        if (members.empty())
        {
            continue;
        }
        EmitInstanceShard(instantiator, result, members, bucket, buckets, false);
    }
}

} // namespace Agni
