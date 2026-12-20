#ifndef AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_

#include <string_view>
#include <vector>

#include "base/digest.h"
#include "cache/snapshot/snapshot_store.h"

namespace crux::snapshot_internal {

Digest ComputeSnapshotMac(const Digest& secret, std::string_view header16,
                          std::string_view payload);
Digest ComputeManifestDigest(const std::vector<StdSnapshotUnitIndex>& units,
                             const std::vector<StdSnapshotExportRoute>& routes);

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_
