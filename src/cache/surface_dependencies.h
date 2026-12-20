#ifndef AGNI_SRC_CACHE_SURFACE_DEPENDENCIES_H_
#define AGNI_SRC_CACHE_SURFACE_DEPENDENCIES_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "model/surface_hash.h"

namespace crux {

constexpr size_t surface_dep_entry_limit = size_t{1} << 20;
constexpr size_t surface_dep_max_bytes = size_t{64} << 20;
size_t surface_dep_size_bound(size_t entries);

struct SurfaceDepManifest {
  Digest slot_key{};
  std::vector<SurfaceDependency> deps;
  bool operator==(const SurfaceDepManifest&) const = default;
};

uint8_t split_surface_changed_mask(const SplitSurfaceHash& prev,
                                   const SplitSurfaceHash& next);
bool surface_dependency_matches(const SurfaceDependency& recorded,
                                const SplitSurfaceHash& upstream,
                                bool current_replace_bit);
Digest consumed_surface_digest(const Digest& secret, const Digest& unit_key,
                               uint8_t consumed_mask, bool replace_bit,
                               const SplitSurfaceHash& upstream);
Digest combine_consumed_surface_key(const Digest& secret,
                                    const std::vector<SurfaceDependency>& deps);

std::optional<std::string> format_surface_deps(
    const Digest& secret, const SurfaceDepManifest& manifest);
std::optional<SurfaceDepManifest> parse_surface_deps(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = surface_dep_max_bytes);
std::optional<SurfaceDepManifest> read_surface_deps(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool write_surface_deps(const Digest& secret, const std::filesystem::path& dir,
                        const SurfaceDepManifest& manifest);

// L4.9 (docs/architecture/l4-3-l4-4-l4-9-incremental.md): upstream dependency
// surface record for per-package checked snapshots (`.cxpkgmod`), consuming
// ONLY the facets in `consumed_mask`.
struct PackageSnapshotDep {
  std::string package_id;
  Digest surface_key{};
  uint8_t consumed_mask = 0;  // non-zero subset of SurfaceFacet::All (1..15)
  bool replace_bit = false;
  SplitSurfaceHash surface{};
  bool operator==(const PackageSnapshotDep&) const = default;
};

Digest package_surface_context_digest(
    const Digest& secret, std::string_view summary_context,
    std::string_view package_id, const std::filesystem::path& package_root,
    const std::vector<PackageSnapshotDep>& upstream_deps);
bool package_snapshot_deps_match(
    const std::vector<PackageSnapshotDep>& recorded,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SURFACE_DEPENDENCIES_H_
