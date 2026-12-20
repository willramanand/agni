#ifndef AGNI_SRC_PARTITION_CROSS_UNIT_H_
#define AGNI_SRC_PARTITION_CROSS_UNIT_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace crux {

struct Function;
struct Cgu;
struct Partition;

size_t FunctionSourceBytes(const Function& f);
// Whether `f`'s own unit CGU (of `buckets` buckets) defines it `hidden` (other
// CGUs may call it) rather than `internal`.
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
// P2 a3 / a4 (D-P2.30): with cross_unit_inline, the unit whose body a CGU
// calling `f` from another unit lowers as its own copy (lowering/module.cpp
// import_body): an instance no own function placed, a private function reached
// from a copy, or a small (<= 1 KB source or `inline`, not `noinline`) copyable
// one. Nothing = a call to the external symbol. The build cache keys each CGU
// on these answers (cache/cgu_keys.h copy_key), so this is the one place that
// decides.
std::optional<size_t> CopiedFrom(const Partition& partition, const Function& f);
// G0.3 A4: overload considering depth-0 loop-hot eligibility (`loop_called`
// callee <= loop_hot_max_bytes).
std::optional<size_t> CopiedFrom(const Partition& partition, const Function& f,
                                 bool loop_hot, size_t depth);
// G0.3 A4 (§4.2): collects link names of functions invoked directly inside loop
// bodies in `cgu`.
std::unordered_set<std::string> CollectLoopCalled(const Cgu& cgu);

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_CROSS_UNIT_H_
