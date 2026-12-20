#ifndef AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_
#define AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/surface_dependencies.h"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni {

SplitSurfaceHash ComputePackageSplitSurface(const Program& program,
                                            std::string_view package_id);
bool PackageHasReplaceBit(const Program& program, std::string_view package_id);
std::optional<std::vector<PackageSnapshotDep>> ComputePackageSnapshotDeps(
    const Program& program, std::string_view package_id,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    const std::unordered_map<std::string, Digest>& upstream_surface_keys);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_
