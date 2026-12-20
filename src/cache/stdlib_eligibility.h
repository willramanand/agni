#ifndef AGNI_SRC_CACHE_STDLIB_ELIGIBILITY_H_
#define AGNI_SRC_CACHE_STDLIB_ELIGIBILITY_H_

#include <cstddef>

namespace crux {

struct Program;
struct Partition;

// Returns true iff CGU `index` belongs strictly to `shipped_std` (a
// `shipped_std` unit CGU or a canonical pure-`shipped_std` `<std-instances>`
// shard; never entry, whole_program, user units, or user-dependent
// `<instances>` shards, and every provider / template / function unit is
// `shipped_std`).
bool is_std_cache_eligible(const Program& program, const Partition& cgus,
                           size_t index);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_STDLIB_ELIGIBILITY_H_
