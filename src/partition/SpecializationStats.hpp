#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{

struct SpecializationFanOutEntry
{
    std::string m_TemplateId;
    uint64_t m_Count = 0;
};

struct SpecializationStats
{
    uint64_t m_Requests = 0;
    uint64_t m_UniqueIdentities = 0;
    uint64_t m_SameRequestDedupHits = 0;
    uint64_t m_Substitutions = 0;
    uint64_t m_SubstitutionCacheHits = 0;
    uint64_t m_BodiesCloned = 0;
    uint64_t m_ConcreteBorrowChecks = 0;
    uint64_t m_VerdictCacheReuses = 0;
    uint64_t m_PartitionMemoReuses = 0;
    uint64_t m_ReachableInstances = 0;
    uint64_t m_AsyncPollHelpers = 0;
    uint64_t m_KeysRecomputed = 0;
    uint64_t m_KeysDeltaReused = 0;
    uint64_t m_BodySharingEligible = 0;
    uint64_t m_BodySharingShared = 0;
    std::vector<SpecializationFanOutEntry> m_TopFanOut; // capped at 8, sorted desc by count then asc by id

    void RecordTemplateFanOut(const std::unordered_map<std::string, uint64_t>& counts, size_t maxEntries = 8)
    {
        m_TopFanOut.clear();
        m_TopFanOut.reserve(counts.size());
        for (const auto& [k_Id, k_Count] : counts)
        {
            if (!k_Id.empty() && k_Count > 0)
            {
                m_TopFanOut.push_back(SpecializationFanOutEntry{k_Id, k_Count});
            }
        }
        std::sort(m_TopFanOut.begin(), m_TopFanOut.end(),
                  [](const SpecializationFanOutEntry& a, const SpecializationFanOutEntry& b)
                  {
                      if (a.m_Count != b.m_Count)
                      {
                          return a.m_Count > b.m_Count;
                      }
                      return a.m_TemplateId < b.m_TemplateId;
                  });
        if (m_TopFanOut.size() > maxEntries)
        {
            m_TopFanOut.resize(maxEntries);
        }
    }
};

} // namespace Agni
