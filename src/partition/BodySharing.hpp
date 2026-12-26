#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

struct Function;
struct Partition;
struct Program;

enum class GenericBodySharingMode : uint8_t
{
    Off = 0,     // default (independent guarded experiment)
    Observe = 1, // analyze and report eligible/shareable counts only
    Use = 2      // compute canonical shared body keys for provably safe unused-param instances
};

auto ResolveGenericBodySharingMode() -> GenericBodySharingMode;

struct BodySharingContext
{
    std::string m_DebugLevel = "none"; // must be "none" for sharing (debug info observes exact type/symbol)
    bool m_AddressTaken = false;       // fn address observed -> decline
    bool m_ReflectionObserved = false; // reflection/meta observed -> decline
    bool m_Exported = false;           // exported symbol -> decline
};

struct BodySharingSummary
{
    uint64_t m_TemplatesAnalyzed = 0;
    uint64_t m_TemplatesWithUnusedParams = 0;
    uint64_t m_InstancesEligible = 0;
    uint64_t m_InstancesShareable = 0; // instances collapsing onto an existing shared body key
    // Maps concrete instance link_name -> canonical shared body key (populated in Observe/Use modes).
    std::unordered_map<std::string, std::string> m_SharedKeys;
};

// Returns a bool vector of size tmpl.m_Generics.size() where result[i] == true
// ONLY if generic parameter i is provably unused in tmpl's signature, body,
// calls, types, sizeof/alignof/meta/reflect, constants, drops, closures, and assertions.
auto AnalyzeUnusedTypeParams(const Function& tmpl) -> std::vector<bool>;

// Computes a canonical shared body key erasing ONLY provably unused type parameters.
// Returns std::nullopt if sharing is unsafe or ineligible (non-none debug, exported,
// address-taken, reflection-observed, async, unsafe, const-for, zero unused params, or
// parameter/arg count mismatch).
// NEVER merges semantic checks or erases any used parameter (equal size alone proves nothing!).
auto ComputeSharedBodyKey(const Program& program, const Function& tmpl, const std::vector<Type>& args,
                          const BodySharingContext& ctx) -> std::optional<std::string>;

// Exact overload when caller holds Instantiator's per-instance template/args arrays.
auto AnalyzePartitionBodySharing(const Program& program, const Partition& partition,
                                 std::span<const Function* const> templates,
                                 std::span<const std::vector<Type>> argsOf, std::string_view debugLevel)
    -> BodySharingSummary;

} // namespace Agni
