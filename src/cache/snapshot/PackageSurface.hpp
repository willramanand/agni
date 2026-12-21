#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

auto ComputePackageSplitSurface(const Program& program, std::string_view packageId) -> SplitSurfaceHash;
auto PackageHasReplaceBit(const Program& program, std::string_view packageId) -> bool;
auto ComputePackageSnapshotDeps(
    const Program& program, std::string_view packageId,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates,
    const std::unordered_map<std::string, Digest>& upstreamSurfaceKeys)
    -> std::optional<std::vector<PackageSnapshotDep>>;

} // namespace Agni
