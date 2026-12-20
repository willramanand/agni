#ifndef AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_STORE_H_
#define AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_STORE_H_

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
#include "cache/snapshot/format.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/surface_dependencies.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "platform/file_stat.h"

namespace crux {

// L4.9: Generalized per-package checked snapshots (`.cxpkgmod`).
struct PackageSourceInput {
  std::string rel_path;
  Digest source_blake3{};
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
};

// NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
struct PackageSnapshot {
  std::string package_id;
  SplitSurfaceHash package_surface{};
  std::vector<PackageSnapshotDep> upstream_deps;
  std::vector<PackageSourceInput> std_inputs;
  std::vector<PackageSourceInput> facade_inputs;
  StdSnapshot bundle;
};

// Share successful checks across packages in a single build. Each package
// must still match its own recorded digest for the shared input.
bool package_inputs_fresh(const PackageSnapshot& snapshot,
                          const std::filesystem::path& root,
                          const std::filesystem::path& package_root,
                          int64_t now_ns,
                          std::unordered_map<std::string, Digest>& verified);

Digest package_snapshot_context_digest(
    std::string_view summary_context, std::string_view package_id,
    const std::filesystem::path& package_root,
    const std::vector<PackageSnapshotDep>& upstream_deps = {});

std::optional<std::string> serialize_package_snapshot(
    const Digest& secret, const Digest& context_digest,
    std::string_view package_id, const std::filesystem::path& package_root,
    const SplitSurfaceHash& package_surface,
    const std::vector<PackageSnapshotDep>& upstream_deps,
    const Program& program);

std::optional<PackageSnapshot> parse_package_snapshot(
    const Digest& secret, std::string_view expected_package_id,
    const Digest& expected_context_digest, std::string bytes,
    size_t max_bytes = std_snapshot_max_bytes);

std::optional<PackageSnapshot> read_package_snapshot(
    const Digest& secret, std::string_view expected_package_id,
    const Digest& expected_context_digest, const std::filesystem::path& file,
    size_t max_bytes = std_snapshot_max_bytes);

bool write_package_snapshot(const std::filesystem::path& dir,
                            std::string_view filename,
                            const std::string& bytes);

size_t hydrate_package_snapshot_program(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states = {},
    bool require_surface_match = false);

bool hydrate_package_snapshot_units(
    const PackageSnapshot& snapshot, const std::filesystem::path& package_root,
    Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states = {},
    bool require_surface_match = false, int64_t now_ns = std_snapshot_now_ns());

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_STORE_H_
