#ifndef AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_
#define AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/surface_dependencies.h"
#include "model/program.h"
#include "model/surface_hash.h"

namespace crux {

SplitSurfaceHash compute_package_split_surface(const Program& program,
                                               std::string_view package_id);
bool package_has_replace_bit(const Program& program,
                             std::string_view package_id);
std::optional<std::vector<PackageSnapshotDep>> compute_package_snapshot_deps(
    const Program& program, std::string_view package_id,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    const std::unordered_map<std::string, Digest>& upstream_surface_keys);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_H_
