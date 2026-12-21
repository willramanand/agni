#pragma once

#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::snapshot_internal {

Digest ComputeSnapshotMac(const Digest& secret, std::string_view header16,
                          std::string_view payload);
Digest ComputeManifestDigest(const std::vector<StdSnapshotUnitIndex>& units,
                             const std::vector<ModuleExportRoute>& routes);

}  // namespace Agni::snapshot_internal
