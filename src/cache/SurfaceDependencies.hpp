#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

constexpr size_t k_SurfaceDepEntryLimit = size_t{1} << 20U;
constexpr size_t k_SurfaceDepMaxBytes = size_t{64} << 20U;
auto SurfaceDepSizeBound(size_t entries) -> size_t;

struct SurfaceDepManifest
{
    Digest m_SlotKey{};
    std::vector<SurfaceDependency> m_Deps;
    auto operator==(const SurfaceDepManifest&) const -> bool = default;
};

auto SplitSurfaceChangedMask(const SplitSurfaceHash& prev, const SplitSurfaceHash& next) -> uint8_t;
auto SurfaceDependencyMatches(const SurfaceDependency& recorded, const SplitSurfaceHash& upstream,
                              bool currentReplaceBit) -> bool;
auto ConsumedSurfaceDigest(const Digest& secret, const Digest& unitKey, uint8_t consumedMask, bool replaceBit,
                           const SplitSurfaceHash& upstream) -> Digest;
auto CombineConsumedSurfaceKey(const Digest& secret, const std::vector<SurfaceDependency>& deps) -> Digest;

auto FormatSurfaceDeps(const Digest& secret, const SurfaceDepManifest& manifest) -> std::optional<std::string>;
auto ParseSurfaceDeps(const Digest& secret, std::string_view bytes, size_t maxBytes = k_SurfaceDepMaxBytes)
    -> std::optional<SurfaceDepManifest>;
auto ReadSurfaceDeps(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<SurfaceDepManifest>;
auto WriteSurfaceDeps(const Digest& secret, const std::filesystem::path& dir, const SurfaceDepManifest& manifest)
    -> bool;

// L4.9 (docs/architecture/incremental-semantic-architecture.md): upstream dependency
// surface record for per-package checked snapshots (`.agnipkgmod`), consuming
// ONLY the facets in `consumed_mask`.
struct PackageSnapshotDep
{
    std::string m_PackageId;
    Digest m_SurfaceKey{};
    uint8_t m_ConsumedMask = 0; // non-zero subset of SurfaceFacet::All (1..15)
    bool m_ReplaceBit = false;
    SplitSurfaceHash m_Surface{};
    auto operator==(const PackageSnapshotDep&) const -> bool = default;
};

auto PackageSurfaceContextDigest(const Digest& secret, std::string_view summaryContext, std::string_view packageId,
                                 const std::filesystem::path& packageRoot,
                                 const std::vector<PackageSnapshotDep>& upstreamDeps) -> Digest;
auto PackageSnapshotDepsMatch(const std::vector<PackageSnapshotDep>& recorded,
                              const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates)
    -> bool;

} // namespace Agni
