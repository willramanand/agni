#pragma once
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Manifest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
namespace Agni
{
struct FileRequest;
struct NoopProbe;
struct SnapshotPlan;
enum class IrFault;

// One cache slot under the caller's output lock. Verified records carry
// across validation and publication so reverting a source edit can reuse a
// previous object. Shared objects and the stat index live outside the slot.
struct CacheState
{
    [[nodiscard]]
    static auto ResolveSecret(const FileRequest& request, const NoopProbe& probe, SnapshotPlan& snapshots,
                              bool useStore) -> std::expected<Digest, std::string>;
    CacheState(const FileRequest& request, IrFault fault, Digest secret, const std::filesystem::path& directory,
               const std::filesystem::path& objectDirectory);

    const std::filesystem::path k_IrDirectory;
    const std::filesystem::path k_ManifestFile;
    const std::filesystem::path k_RuntimeObject;
    const std::filesystem::path k_CopiesFile;
    const std::filesystem::path k_DevDepsSidecarFile;
    const bool k_UseStore;
    const Digest k_Secret;
    StatIndex m_StatIndex;
    const ObjectStore k_Store;
    std::optional<Manifest> m_Manifest;
    std::optional<std::vector<CopyRecord>> m_CopyRecords;
    std::filesystem::path m_PlacedDevDepsRuntime;
    std::optional<FileDigest> m_PlacedDevDepsDigest;
    std::vector<std::pair<std::filesystem::path, FileDigest>> m_PlacedDevDepsExtra;
};
} // namespace Agni
