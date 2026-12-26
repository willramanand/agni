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

namespace Agni
{
namespace Fs = std::filesystem;

auto CacheState::ResolveSecret(const FileRequest& request, const NoopProbe& probe, SnapshotPlan& snapshots,
                               bool useStore) -> std::expected<Digest, std::string>
{
    Digest secret;
    if (probe.m_SecretValue)
    {
        secret = *probe.m_SecretValue;
    }
    else
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        secret = *loaded;
    }
    if (useStore)
    {
        snapshots.EnsureStdCache(request, secret);
    }
    return secret;
}

CacheState::CacheState(const FileRequest& request, IrFault fault, Digest secret, const Fs::path& directory,
                       const Fs::path& objectDirectory)
    : k_IrDirectory(directory / "ir"), k_ManifestFile(directory / "manifest"), k_RuntimeObject(directory / "panic.o"),
      k_CopiesFile(directory / "copies"), k_DevDepsSidecarFile(directory / "dev-deps-sidecar"),
      // A cached success must never hide a fault (D41). Emitting fresh textual
      // IR or optimization reports/assembly requires every unit to be lowered even on a cache hit (D59).
      k_UseStore(fault == IrFault::None && !request.m_EmitLlvm && !request.WantsOptInspection()), k_Secret(secret),
      m_StatIndex(
          secret,
          [&]
          {
              std::error_code ec;
              const auto k_P = Fs::absolute(request.m_CacheRoot / "stat-index.v1", ec);
              return ec ? (request.m_CacheRoot / "stat-index.v1") : k_P;
          }(),
          request.m_NoIncremental || !k_UseStore || StatIndexBypassed()),
      k_Store(objectDirectory, secret)
{
}
} // namespace Agni
