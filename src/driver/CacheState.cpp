#include "driver/CacheState.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include "backend/IrFailure.hpp"
#include "base/Digest.hpp"
#include "cache/KeyFile.hpp"
#include "cache/StatIndex.hpp"
#include "driver/FileRequest.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/SnapshotPlan.hpp"

namespace Agni {
namespace fs = std::filesystem;

std::expected<Digest, std::string> CacheState::ResolveSecret(
    const FileRequest& request, const NoopProbe& probe, SnapshotPlan& snapshots,
    bool use_store) {
  Digest secret;
  if (probe.secret_value) {
    secret = *probe.secret_value;
  } else {
    auto loaded = LoadOrCreateCacheSecret();
    if (!loaded) {
      return std::unexpected(loaded.error());
    }
    secret = *loaded;
  }
  if (use_store) snapshots.EnsureStdCache(request, secret);
  return secret;
}

CacheState::CacheState(const FileRequest& request, IrFault fault, Digest secret,
                       const fs::path& directory,
                       const fs::path& object_directory)
    : ir_directory(directory / "ir"),
      manifest_file(directory / "manifest"),
      runtime_object(directory / "panic.o"),
      copies_file(directory / "copies"),
      dev_deps_sidecar_file(directory / "dev-deps-sidecar"),
      // A cached success must never hide a fault (D41). Emitting fresh textual
      // IR requires every unit to be lowered even on a cache hit (D59).
      use_store(fault == IrFault::None && !request.emit_llvm),
      secret(secret),
      stat_index(secret,
                 [&] {
                   std::error_code ec;
                   auto p = fs::absolute(request.cache_root / "stat-index.v1", ec);
                   return ec ? (request.cache_root / "stat-index.v1") : p;
                 }(),
                 request.no_incremental || !use_store || StatIndexBypassed()),
      store(object_directory, secret) {}
}  // namespace Agni
