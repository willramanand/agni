#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "partition/Partition.hpp"

namespace Agni
{

struct Function;

enum class CostModelMode : uint8_t
{
    Off,
    Shadow
};

[[nodiscard]]
auto ParseCostModelMode() -> CostModelMode;

struct StructuralBodyScore
{
    uint32_t m_ScalarOps = 0;
    uint32_t m_MemOps = 0;
    uint32_t m_Branches = 0;
    uint32_t m_DirectCalls = 0;
    uint32_t m_IndirectCalls = 0;
    uint32_t m_Loops = 0;
    uint32_t m_TotalScore = 0;
    uint32_t m_BenefitScore = 0;
    bool m_IncompleteBody = false;
    size_t m_SourceBytes = 0;
};

struct CrossUnitCostEntry
{
    std::string m_LinkName;
    CopyOrigin m_Origin = CopyOrigin::Root;
    size_t m_SourceBytes = 0;
    StructuralBodyScore m_Score;
    bool m_BytePolicyAccepts = false;
    bool m_StructuralPolicyAccepts = false;
    bool m_CombinedPolicyAccepts = false;
};

struct CrossUnitCostSummary
{
    bool m_Active = false;
    uint64_t m_Evaluated = 0;
    uint64_t m_Agreed = 0;
    uint64_t m_ByteOnlyAccepts = 0;
    uint64_t m_StructuralOnlyAccepts = 0;
    uint64_t m_CombinedAccepts = 0;
    uint64_t m_AvgScore = 0;
    double m_ComputeMs = 0.0;
};

struct CrossUnitCostShadow
{
    CrossUnitCostSummary m_Summary;
    std::vector<CrossUnitCostEntry> m_Entries;
};

[[nodiscard]]
auto EvaluateStructuralBodyScore(const Function& fn) -> StructuralBodyScore;

[[nodiscard]]
auto BuildCrossUnitCostShadow(const Partition& partition) -> std::shared_ptr<CrossUnitCostShadow>;

} // namespace Agni
