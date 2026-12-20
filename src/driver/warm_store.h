#ifndef AGNI_SRC_DRIVER_WARM_STORE_H_
#define AGNI_SRC_DRIVER_WARM_STORE_H_

#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "partition/Reachability.hpp"

namespace Agni {
struct BodySummaries;
struct Program;
struct Source;
struct WarmRecheck;

// Build-only state borrowed until publication. A new cache entry takes
// ownership of the vectors and the reachability map, but copies predictions.
struct WarmBuildData {
  const Digest& secret;
  std::vector<std::string>& unit_inputs;
  std::vector<std::string>& source_fingerprints;
  std::vector<Digest>& saved_source_digests;
  std::optional<SummaryReachMap>& summary_reach;
  const BodySummaries* summaries;
};

// Final operation after diagnostics. A successful store consumes source
// and program together. Check-only calls have no build hashes to publish.
void StoreWarmProgram(WarmRecheck& warm, Source& source, Program& program,
                      WarmBuildData* build = nullptr);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_WARM_STORE_H_
