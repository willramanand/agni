#ifndef AGNI_SRC_DRIVER_ARTIFACT_PUBLICATION_H_
#define AGNI_SRC_DRIVER_ARTIFACT_PUBLICATION_H_

#include <cstddef>
#include <expected>
#include <string>

#include "base/Digest.hpp"

namespace Agni {
struct CacheState;
struct CguArtifacts;
struct Partition;
struct Program;
struct SnapshotPlan;

// After emission, use stored paths where possible and keep the staged
// paths as the fallback. Publish only shipped standard-library objects
// and their eligible copied callees to the shared cache.
void PublishBuiltObjects(const Program& program, const Partition& cgus,
                         const SnapshotPlan& snapshots,
                         const CacheState& cache_state, CguArtifacts& artifacts,
                         size_t jobs);

// Called only after the final output has been published. Write copy
// records before the manifest that consumes them.
[[nodiscard]] std::expected<void, std::string> PublishObjectManifest(
    const Partition& cgus, const CacheState& cache_state,
    const CguArtifacts& artifacts, const Digest& executable);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_ARTIFACT_PUBLICATION_H_
