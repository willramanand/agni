#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/Digest.hpp"
#include "cache/FnReusePlan.hpp"
#include "cache/FnSummary.hpp"

namespace Agni
{

struct Function;
class ObjectStore;
struct Partition;
struct Program;
struct Unit;

enum class BuildFnReuseMode : uint8_t
{
    Off,
    Observe,
    Verify,
    Use
};

enum class BuildDemandState : uint8_t
{
    Unknown,
    Dirty,
    SummaryValid,
    ObjectCandidate,
    NeedBody,
    Materialized,
    ObjectValid,
    Rejected
};

struct BuildDemandUnit
{
    std::string m_ModuleName;
    std::string m_PackageId;
    bool m_ShippedStd = false;
    bool m_HasCopiedOut = false;
    Digest m_UnitDeclDigest{};
    Digest m_UpstreamDigest{};
    Digest m_UnitSourceDigest{};
    std::vector<std::string> m_MemberStableIds;

    auto operator==(const BuildDemandUnit&) const -> bool = default;
};

struct BuildDemandCgu
{
    size_t m_CguIndex = 0;
    std::string m_ModuleName;
    size_t m_Bucket = 0;
    size_t m_Buckets = 1;
    bool m_IsInstances = false;
    bool m_IsWholeProgram = false;
    bool m_IsEntry = false;
    Digest m_CguKey{};
    Digest m_ObjectDigest{};
    uint64_t m_ObjectSize = 0;
    std::vector<std::string> m_MemberStableIds;
    std::vector<std::string> m_CopiedCallees;
    std::vector<std::string> m_GeneratedHelpers;

    auto operator==(const BuildDemandCgu&) const -> bool = default;
};

struct BuildDemandFn
{
    std::string m_StableId;
    std::string m_LinkName;
    std::string m_ModuleName;
    size_t m_CguIndex = 0;
    bool m_IsPrivateMonoLeaf = false;
    std::vector<std::string> m_Callees;
    std::vector<std::string> m_NominalTypes;

    auto operator==(const BuildDemandFn&) const -> bool = default;
};

struct BuildDemandRecord
{
    uint32_t m_Version = 1;
    Digest m_ContextDigest{};
    std::vector<BuildDemandUnit> m_Units;
    std::vector<BuildDemandCgu> m_Cgus;
    std::vector<BuildDemandFn> m_Functions;

    auto operator==(const BuildDemandRecord&) const -> bool = default;
};

struct BuildDemandFnDecision
{
    size_t m_UnitIndex = 0;
    size_t m_FnIndex = 0;
    std::string m_StableId;
    std::string m_LinkName;
    // Separate production fields: a function can belong to a valid object
    // while still requiring a typed body (e.g., cross-unit copy consumer).
    bool m_ObjectValid = false;
    bool m_BodyRequired = true;
    BuildDemandState m_DisplayState = BuildDemandState::Unknown;
    std::string_view m_Reason;
    const FnBodyRecord* m_FnRecord = nullptr;
    const BuildDemandFn* m_DemandFn = nullptr;
};

struct BuildDemandStats
{
    BuildFnReuseMode m_Mode = BuildFnReuseMode::Off;
    uint64_t m_PredictedSkips = 0;
    uint64_t m_AdoptedSkips = 0;
    uint64_t m_ObjectValidUnits = 0;
    uint64_t m_ObjectValidCgus = 0;
    uint64_t m_DirtyUnits = 0;
    uint64_t m_MissingObjectUnits = 0;
    uint64_t m_MaterializedUnits = 0;
    uint64_t m_ObserveActualHits = 0;
    uint64_t m_ObserveOverpredicted = 0;
    uint64_t m_ObserveUnderpredicted = 0;
};

struct BuildDemandPlan
{
    BuildDemandStats m_Stats;
    std::vector<BuildDemandFnDecision> m_Decisions;
    std::unordered_map<std::string, size_t> m_DecisionByStableId;
    std::vector<bool> m_UnitObjectValid;
};

inline constexpr uint32_t k_BuildDemandVersion = 1;
inline constexpr size_t k_BuildDemandMaxBytes = size_t{16} * size_t{1024} * size_t{1024};
inline constexpr size_t k_BuildDemandMaxUnits = 65536;
inline constexpr size_t k_BuildDemandMaxCgus = 65536;
inline constexpr size_t k_BuildDemandMaxFns = 262144;
inline constexpr size_t k_BuildDemandMaxList = 16384;

// Reads AGNI_INTERNAL_BUILD_FN_REUSE: off|observe|verify|use (default Off).
[[nodiscard]]
auto ParseBuildFnReuseMode() -> BuildFnReuseMode;

[[nodiscard]]
auto BuildFnReuseModeName(BuildFnReuseMode mode) -> std::string;

[[nodiscard]]
auto BuildDemandStateName(BuildDemandState state) -> std::string_view;

[[nodiscard]]
auto IsStrictBuildReuseLeaf(const Unit& unit, const Function& fn, const FnReuseDecision& fnDecision) -> bool;

[[nodiscard]]
auto FormatBuildDemand(const Digest& secret, const BuildDemandRecord& record, size_t maxBytes = k_BuildDemandMaxBytes)
    -> std::optional<std::string>;

[[nodiscard]]
auto ParseBuildDemand(const Digest& secret, std::string_view bytes, size_t maxBytes = k_BuildDemandMaxBytes)
    -> std::optional<BuildDemandRecord>;

[[nodiscard]]
auto ReadBuildDemand(const Digest& secret, const std::filesystem::path& file, size_t maxBytes = k_BuildDemandMaxBytes)
    -> std::optional<BuildDemandRecord>;

[[nodiscard]]
auto PlanBuildDemandReuse(const Program& program, const Digest& secret, const Digest& contextDigest,
                          const BuildDemandRecord* previous, const FnReusePlan& fnReusePlan,
                          const ObjectStore& objectStore, BuildFnReuseMode mode) -> BuildDemandPlan;

[[nodiscard]]
auto CollectBuildDemandRecord(const Program& program, const Partition& cgus, const std::vector<Digest>& cguKeys,
                              const std::vector<Digest>& objectDigests, const std::vector<uint64_t>& objectSizes,
                              const std::vector<std::optional<std::vector<std::string>>>& copiedCallees,
                              const Digest& secret, const Digest& contextDigest, const FnReusePlan* fnReusePlan)
    -> BuildDemandRecord;

} // namespace Agni
