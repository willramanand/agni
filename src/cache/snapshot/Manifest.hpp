#pragma once

#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::SnapshotInternal
{

auto ComputeSnapshotMac(const Digest& secret, std::string_view header16, std::string_view payload) -> Digest;
auto ComputeManifestDigest(const std::vector<StdSnapshotUnitIndex>& units, const std::vector<ModuleExportRoute>& routes)
    -> Digest;

} // namespace Agni::SnapshotInternal
