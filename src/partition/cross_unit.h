#ifndef AGNI_SRC_PARTITION_CROSS_UNIT_H_
#define AGNI_SRC_PARTITION_CROSS_UNIT_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace Agni {

struct Function;
struct Cgu;
struct Partition;

size_t FunctionSourceBytes(const Function& f);
// Whether other units can call the function through a hidden symbol.
bool CguVisible(const Partition& partition, const Function& f, size_t buckets);
// Lowering prefixes a cross-unit callee with '*' for a loop call. The marker
// affects the copy decision, but is never part of the function's link name.
struct CrossUnitCallee {
  std::string_view name;
  bool loop_hot;
};
inline CrossUnitCallee DecodeCrossUnitCallee(std::string_view entry) {
  const bool loop_hot = entry.starts_with('*');
  return {loop_hot ? entry.substr(1) : entry, loop_hot};
}
// Return the source unit when the callee needs a local copy. Lowering and
// cache keys must agree on private linkage, ownership and inlining thresholds.
std::optional<size_t> CopiedFrom(const Partition& partition, const Function& f);
// G0.3 A4: overload considering depth-0 loop-hot eligibility (`loop_called`
// callee <= loop_hot_max_bytes).
std::optional<size_t> CopiedFrom(const Partition& partition, const Function& f,
                                 bool loop_hot, size_t depth);
// G0.3 A4 (§4.2): collects link names of functions invoked directly inside loop
// bodies in `cgu`.
std::unordered_set<std::string> CollectLoopCalled(const Cgu& cgu);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_CROSS_UNIT_H_
