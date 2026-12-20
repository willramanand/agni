#ifndef AGNI_SRC_CACHE_PARTITION_EFFECTS_H_
#define AGNI_SRC_CACHE_PARTITION_EFFECTS_H_

#include <cstddef>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "model/Program.hpp"
#include "partition/Reachability.hpp"

namespace Agni::cache_internal {

std::string PartitionCompilerFingerprint(const Program& program);
Digest UnitPlacementDigest(const Digest& secret, const Program& program,
                           size_t index, const SummaryReachMap* summary_reach);
Digest DigestFromRaw(std::string_view raw);

}  // namespace Agni::cache_internal

#endif  // AGNI_SRC_CACHE_PARTITION_EFFECTS_H_
