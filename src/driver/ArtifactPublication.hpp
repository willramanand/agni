#pragma once

#include <cstddef>
#include <expected>
#include <string>

#include "base/Digest.hpp"

namespace Agni
{
struct CacheState;
struct CguArtifacts;
struct Partition;
struct Program;
struct SnapshotPlan;

// After emission, use stored paths where possible and keep the staged
// paths as the fallback. Publish only shipped standard-library objects
// and their eligible copied callees to the shared cache.
void PublishBuiltObjects(const Program& program, const Partition& cgus, const SnapshotPlan& snapshots,
                         const CacheState& cacheState, CguArtifacts& artifacts, size_t jobs);

// Called only after the final output has been published. Write copy
// records before the manifest that consumes them.
[[nodiscard]]
auto PublishObjectManifest(const Partition& cgus, const CacheState& cacheState, const CguArtifacts& artifacts,
                           const Digest& executable) -> std::expected<void, std::string>;
} // namespace Agni
