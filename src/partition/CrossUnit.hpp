#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace Agni
{

struct Function;
struct Cgu;
struct Partition;

auto FunctionSourceBytes(const Function& f) -> size_t;
// Whether other units can call the function through a hidden symbol.
auto CguVisible(const Partition& partition, const Function& f, size_t buckets) -> bool;
// Lowering prefixes a cross-unit callee with '*' for a loop call. The marker
// affects the copy decision, but is never part of the function's link name.
struct CrossUnitCallee
{
    std::string_view m_Name;
    bool m_LoopHot;
};
inline auto DecodeCrossUnitCallee(std::string_view entry) -> CrossUnitCallee
{
    const bool k_LoopHot = entry.starts_with('*');
    return {k_LoopHot ? entry.substr(1) : entry, k_LoopHot};
}
// Return whether `f` is a generic instance that directly or transitively calls
// a lifted closure body (so keeping it across a CGU boundary forces a cross-unit
// callback into the caller's closure on every invocation).
auto IsClosureSpecialized(const Partition& partition, const Function& f) -> bool;
auto IsClosureSpecializedLegacy(const Partition& partition, const Function& f) -> bool;
// Return the source unit when the callee needs a local copy. Lowering and
// cache keys must agree on private linkage, ownership and inlining thresholds.
auto CopiedFrom(const Partition& partition, const Function& f) -> std::optional<size_t>;
// G0.3 A4: overload considering depth-0 loop-hot eligibility (`loop_called`
// callee <= loop_hot_max_bytes).
auto CopiedFrom(const Partition& partition, const Function& f, bool loopHot, size_t depth) -> std::optional<size_t>;
// G0.3 A4 (§4.2): collects link names of functions invoked directly inside loop
// bodies in `cgu`.
auto CollectLoopCalled(const Cgu& cgu) -> std::unordered_set<std::string>;

} // namespace Agni
