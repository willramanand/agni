#ifndef AGNI_SRC_CACHE_PARTITION_EFFECTS_H_
#define AGNI_SRC_CACHE_PARTITION_EFFECTS_H_

#include <cstddef>
#include <string>
#include <string_view>

#include "base/digest.h"
#include "codegen/reachability.hpp"
#include "model/program.h"

namespace crux::cache_internal {

std::string partition_compiler_fingerprint(const Program& program);
Digest unit_placement_digest(const Digest& secret, const Program& program,
                             size_t index,
                             const SummaryReachMap* summary_reach);
Digest digest_from_raw(std::string_view raw);

}  // namespace crux::cache_internal

#endif  // AGNI_SRC_CACHE_PARTITION_EFFECTS_H_
