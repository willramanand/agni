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

namespace Agni
{

auto EvaluateInstanceVerdicts(const Program& program, const Instantiator& inst, const Partition& result,
                              const Digest& secret, const Digest& slotKey, const InstanceVerdictCache* previous)
    -> InstanceVerdicts
{
    const size_t k_N = result.m_Instances.size();
    InstanceVerdicts decision(k_N);
    auto& stats = decision.m_Stats;
    stats.m_CacheLoaded = previous != nullptr;
    std::unordered_map<std::string_view, const InstanceVerdictEntry*> prevById;
    if (previous)
    {
        prevById.reserve(previous->m_Entries.size());
        for (const auto& entry : previous->m_Entries)
        {
            prevById.emplace(entry.m_InstanceId, &entry);
        }
    }

    auto keyInputs = BuildVerdictInputs(program, inst, result, slotKey);
    const auto k_FinalKeys = ComputeVerdictKeys(secret, keyInputs, inst.m_Callees);

    InstanceVerdictCache nextCache;
    nextCache.m_SlotKey = slotKey;
    nextCache.m_Entries.reserve(k_N);

    for (size_t i = 0; i < k_N; ++i)
    {
        const auto& ki = keyInputs[i];
        InstanceVerdictEntry entry;
        entry.m_InstanceId = ki.m_InstanceId;
        entry.m_VerdictKey = k_FinalKeys[i];
        entry.m_TemplateDigest = ki.m_TemplateDigest;
        entry.m_SubstitutionDigest = ki.m_SubstitutionDigest;
        entry.m_LayoutDigest = ki.m_LayoutDigest;
        entry.m_ImplDigest = ki.m_ImplDigest;
        entry.m_ConstDigest = ki.m_ConstDigest;
        entry.m_ReceiverResultDigest = ki.m_ReceiverResultDigest;
        entry.m_Passed = true;
        entry.m_IsAsync = result.m_Instances[i]->m_AsyncFunction || result.m_Instances[i]->m_AsyncBody != nullptr;
        entry.m_DepKeys = ki.m_DepKeys;

        if (const auto k_Pit = prevById.find(entry.m_InstanceId); k_Pit == prevById.end())
        {
            ++stats.m_NewCount;
            decision.m_NeedRecheck[i] = 1;
            decision.m_Labels[i] = "new";
        }
        else
        {
            const auto& prev = *k_Pit->second;
            if (prev.m_Passed && DigestEqual(prev.m_VerdictKey, entry.m_VerdictKey))
            {
                ++stats.m_ReusedCount;
                decision.m_NeedRecheck[i] = 0;
                decision.m_Labels[i] = "reused";
            }
            else
            {
                ++stats.m_InvalidatedCount;
                decision.m_NeedRecheck[i] = 1;
                std::string_view reason = "dependency";
                if (!DigestEqual(prev.m_TemplateDigest, entry.m_TemplateDigest))
                {
                    ++stats.m_InvTemplate;
                    reason = "template";
                }
                else if (!DigestEqual(prev.m_SubstitutionDigest, entry.m_SubstitutionDigest))
                {
                    ++stats.m_InvSubstitution;
                    reason = "substitution";
                }
                else if (!DigestEqual(prev.m_LayoutDigest, entry.m_LayoutDigest))
                {
                    ++stats.m_InvLayout;
                    reason = "layout";
                }
                else if (!DigestEqual(prev.m_ImplDigest, entry.m_ImplDigest))
                {
                    ++stats.m_InvImpl;
                    reason = "impl";
                }
                else if (!DigestEqual(prev.m_ConstDigest, entry.m_ConstDigest))
                {
                    ++stats.m_InvConst;
                    reason = "const";
                }
                else if (!DigestEqual(prev.m_ReceiverResultDigest, entry.m_ReceiverResultDigest))
                {
                    ++stats.m_InvReceiverResult;
                    reason = "receiver_result";
                }
                else
                {
                    ++stats.m_InvDependency;
                    reason = "dependency";
                }
                decision.m_Labels[i] = "invalidated:" + std::string(reason);
            }
        }
        nextCache.m_Entries.push_back(std::move(entry));
    }

    // Keep only the current build's entries.
    decision.m_Next = std::move(nextCache);
    return decision;
}

} // namespace Agni
