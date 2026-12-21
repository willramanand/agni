#ifndef AGNI_SRC_DRIVER_CACHE_STATE_H_
#define AGNI_SRC_DRIVER_CACHE_STATE_H_
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Manifest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
namespace Agni {
struct FileRequest;
struct NoopProbe;
struct SnapshotPlan;
enum class IrFault;

// One cache slot under the caller's output lock. Verified records carry
// across validation and publication so reverting a source edit can reuse a
// previous object. Shared objects and the stat index live outside the slot.
struct CacheState {
  [[nodiscard]] static std::expected<Digest, std::string> ResolveSecret(
      const FileRequest& request, const NoopProbe& probe,
      SnapshotPlan& snapshots, bool use_store);
  CacheState(const FileRequest& request, IrFault fault, Digest secret,
             const std::filesystem::path& directory,
             const std::filesystem::path& object_directory);

  const std::filesystem::path ir_directory;
  const std::filesystem::path manifest_file;
  const std::filesystem::path runtime_object;
  const std::filesystem::path copies_file;
  const std::filesystem::path dev_deps_sidecar_file;
  const bool use_store;
  const Digest secret;
  StatIndex stat_index;
  const ObjectStore store;
  std::optional<Manifest> manifest;
  std::optional<std::vector<CopyRecord>> copy_records;
  std::filesystem::path placed_dev_deps_runtime;
  std::optional<FileDigest> placed_dev_deps_digest;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_CACHE_STATE_H_
