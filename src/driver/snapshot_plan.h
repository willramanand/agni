#ifndef AGNI_SRC_DRIVER_SNAPSHOT_PLAN_H_
#define AGNI_SRC_DRIVER_SNAPSHOT_PLAN_H_
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "model/SurfaceHash.hpp"
namespace Agni {
struct FilePlan;
struct FileRequest;
struct BuildIdentity;
struct NoopProbe;
struct Timings;
enum class IrFault;

struct SnapshotOptions {
  bool warm;
  bool retry;
  bool syntax_failed;
  IrFault fault;
};

std::string StdSummaryContext(const FileRequest& file_request,
                              const FilePlan& file_plan,
                              const BuildIdentity& build_identity);

// Owns the loaded snapshots until the program and its borrowed views are
// destroyed. The active index points into loaded_pkg_snapshots. Clearing the
// index on fallback leaves the original storage alive.
struct SnapshotPlan {
  SnapshotPlan();
  SnapshotPlan(const SnapshotPlan&) = delete;
  SnapshotPlan& operator=(const SnapshotPlan&) = delete;
  [[nodiscard]] std::expected<void, std::string> Load(
      const FileRequest& file_request, const FilePlan& file_plan,
      const BuildIdentity& build_identity, NoopProbe& input_probe,
      Timings& timings, SnapshotOptions options);
  void EnsureStdCache(const FileRequest& file_request, const Digest& sec);

  std::optional<StdlibCache> std_cache;
  Digest std_ctx_key{};
  bool std_snapshot_want = false;
  const std::filesystem::path& std_root_canon;
  Digest std_snap_ctx_digest{};
  Digest std_snap_key{};
  std::optional<StdSnapshot> std_snapshot;
  std::vector<std::string> pkg_topo_order;
  std::unordered_map<std::string, PackageSnapshot> loaded_pkg_snapshots;
  std::unordered_map<std::string, const PackageSnapshot*> active_pkg_snapshots;
  std::unordered_map<std::string, std::filesystem::path> pkg_roots;
  std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>
      pkg_upstream_states;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_SNAPSHOT_PLAN_H_
