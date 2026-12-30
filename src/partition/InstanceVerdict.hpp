#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

class Instantiator;
struct Partition;
struct Program;

struct InstanceVerdictEntry
{
    std::string m_InstanceId;
    Digest m_VerdictKey{};
    Digest m_TemplateDigest{};
    Digest m_SubstitutionDigest{};
    Digest m_LayoutDigest{};
    Digest m_ImplDigest{};
    Digest m_ConstDigest{};
    Digest m_ReceiverResultDigest{};
    bool m_Passed = true;
    bool m_IsAsync = false;
    std::vector<Digest> m_DepKeys;
    auto operator==(const InstanceVerdictEntry&) const -> bool = default;
};

struct InstanceVerdictCache
{
    Digest m_SlotKey{};
    std::vector<InstanceVerdictEntry> m_Entries;
    auto operator==(const InstanceVerdictCache&) const -> bool = default;
};

struct InstanceVerdictStats
{
    uint64_t m_TotalInstances = 0;
    uint64_t m_NewCount = 0;
    uint64_t m_ReusedCount = 0;
    uint64_t m_InvalidatedCount = 0;
    uint64_t m_InvTemplate = 0;
    uint64_t m_InvSubstitution = 0;
    uint64_t m_InvLayout = 0;
    uint64_t m_InvImpl = 0;
    uint64_t m_InvConst = 0;
    uint64_t m_InvReceiverResult = 0;
    uint64_t m_InvDependency = 0;
    bool m_CacheLoaded = false;
    bool m_TamperFallback = false;
    bool m_Written = false;
};

// Recheck mask and report labels use the same order as Partition::instances.
// A missing next record means verdict reuse was bypassed.
struct InstanceVerdicts
{
    explicit InstanceVerdicts(size_t count) : m_NeedRecheck(count, 1), m_Labels(count, "new")
    {
        m_Stats.m_TotalInstances = count;
    }

    std::vector<uint8_t> m_NeedRecheck;
    std::vector<std::string> m_Labels;
    InstanceVerdictStats m_Stats;
    std::optional<InstanceVerdictCache> m_Next;
};

auto EvaluateInstanceVerdicts(const Program& program, const Instantiator& inst, const Partition& result,
                              const Digest& secret, const Digest& slotKey, const InstanceVerdictCache* previous)
    -> InstanceVerdicts;

} // namespace Agni
