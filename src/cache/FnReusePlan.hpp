#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/Digest.hpp"
#include "cache/FnSummary.hpp"

namespace Agni
{

struct Function;
struct Program;
struct Unit;

enum class FnReuseMode : uint8_t
{
    Off,
    Observe,
    Verify,
    Use
};

struct FnReuseStats
{
    FnReuseMode m_Mode = FnReuseMode::Off;
    uint64_t m_Eligible = 0;
    uint64_t m_PredictedHits = 0;
    uint64_t m_AdoptedHits = 0;
    uint64_t m_BodyChanged = 0;
    uint64_t m_DepInvalidated = 0;
    uint64_t m_SccInvalidated = 0;
    uint64_t m_Excluded = 0;
    uint64_t m_MaterializedForLowering = 0;
};

struct FnReuseDecision
{
    size_t m_UnitIndex = 0;
    size_t m_FnIndex = 0;
    std::string m_StableId;
    bool m_Reusable = false;
    FnReuseStage m_Stage = FnReuseStage::LeafA;
    std::string_view m_Reason; // stable static category string
    const FnBodyRecord* m_Record = nullptr;
};

struct FnReuseGraphNode
{
    std::string m_Id;
    bool m_LocallyDirty = false;
    std::vector<std::string> m_Deps; // outgoing provider IDs this node depends on
};

struct PlannedFnMeta
{
    size_t m_UnitIndex = 0;
    size_t m_FnIndex = 0;
    std::string m_StableId;
    FnReuseStage m_Stage = FnReuseStage::LeafA;
    Digest m_UnitDeclDigest{};
    Digest m_UpstreamDigest{};
    Digest m_BodyDigest{};
    Digest m_OwnershipKey{};
    std::vector<std::string> m_DirectCallees;
};

struct FnReusePlan
{
    FnReuseStats m_Stats;
    std::vector<FnReuseDecision> m_Decisions;
    std::unordered_map<std::string, size_t> m_DecisionById;
    std::vector<PlannedFnMeta> m_PreCheckMetas;
};

// Reads AGNI_INTERNAL_FN_REUSE: off|observe|verify|use (default Use for check, Off for build).
[[nodiscard]]
auto ParseFnReuseMode(bool isCheckCommand) -> FnReuseMode;

[[nodiscard]]
auto ComputeFnStableId(const Unit& unit, const Function& fn) -> std::string;

[[nodiscard]]
auto ComputeFnBodyDigest(const Digest& secret, const Unit& unit, const Function& fn) -> Digest;

[[nodiscard]]
auto ComputeUnitDeclSurfaceDigest(const Digest& secret, const Unit& unit) -> Digest;

[[nodiscard]]
auto ComputeUpstreamSurfaceDigest(const Digest& secret, const Program& program, size_t unitIndex) -> Digest;

[[nodiscard]]
auto ComputeFnOwnershipKey(const Digest& secret, const Digest& contextDigest, const Digest& bodyDigest,
                           const Digest& unitDeclDigest, const Digest& upstreamDigest, const Function& fn) -> Digest;

[[nodiscard]]
auto IsNonProjectionSingleReturn(const Function& fn) -> bool;

[[nodiscard]]
auto CollectDirectCalleeIds(const Program& program, const Unit& unit, const Function& fn) -> std::vector<std::string>;

// Pure graph solver: Tarjan SCC + transitive consumer invalidation.
[[nodiscard]]
auto PropagateDirtyScc(const std::vector<FnReuseGraphNode>& nodes) -> std::unordered_map<std::string, std::string_view>;

[[nodiscard]]
auto PlanFunctionReuse(const Program& program, const Digest& secret, const Digest& contextDigest,
                       const FnSummaryFile* previous, FnReuseMode mode, bool materializingForBuild) -> FnReusePlan;

[[nodiscard]]
auto CollectFunctionSummaries(const Program& program, const Digest& secret, const Digest& contextDigest,
                              const FnReusePlan* appliedPlan, const FnSummaryFile* previous) -> FnSummaryFile;

} // namespace Agni
