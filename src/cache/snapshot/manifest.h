#ifndef AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_

#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/snapshot_store.h"
#include "source/ExportRoute.hpp"

namespace Agni::snapshot_internal {

Digest ComputeSnapshotMac(const Digest& secret, std::string_view header16,
                          std::string_view payload);
Digest ComputeManifestDigest(const std::vector<StdSnapshotUnitIndex>& units,
                             const std::vector<ModuleExportRoute>& routes);

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MANIFEST_H_
