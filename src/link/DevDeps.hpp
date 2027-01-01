#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Products.hpp"
#include "link/StdBundle.hpp"

namespace Agni
{

// Phase 8B: `--dev-shared-deps` (`AGNI_DEV_SHARED_DEPS=1`) pre-linked dynamic
// dev dependencies.
constexpr std::uint64_t k_DevDepsMaxBytes = std::uint64_t{256} << 20U; // 256 MiB

struct DevDepsVendorMember
{
    std::string m_Name;      // archive filename (sorted into key)
    std::string m_RawDigest; // raw BLAKE3 hex digest of the archive bytes
    std::filesystem::path m_Path;
};

struct DevDepsKeyInput
{
    std::string m_Triple;
    std::string m_Arch;
    std::string m_DebugName;
    std::string m_LinkerIdentity;
    std::string m_RuntimeFp;
    std::string m_Int128Fp;
    std::vector<std::string> m_SystemLinks;
    std::vector<StdBundleMember> m_StdMembers;
    std::vector<DevDepsVendorMember> m_VendorMembers;
    bool m_IncludeRuntime = false;
    int m_OptLevel = 0;
    bool m_HasDepPackages = false;
    std::optional<Digest> m_ExportListDigest;
};

struct DevDepsMeta
{
    FileDigest m_Dll{};
    FileDigest m_Implib{}; // Windows only; size==0 on Linux
};

auto DevDepsKey(const Digest& secret, const DevDepsKeyInput& input) -> Digest;
auto FormatDevDepsMeta(const Digest& secret, std::string_view key, const DevDepsMeta& meta) -> std::string;
auto ParseDevDepsMeta(const Digest& secret, std::string_view key, std::string_view bytes) -> std::optional<DevDepsMeta>;

struct DevDepsShardArtifact
{
    std::filesystem::path m_RuntimeLib; // `<cache_root>/dev-deps/dev-deps-<key32>-s<idx>.dll`
    std::filesystem::path m_LinkInput;  // `.lib` import library
    FileDigest m_RuntimeDigest{};       // verified keyed FileDigest of `m_RuntimeLib`
};

struct DevDepsShardInput
{
    std::vector<StdBundleMember> m_StdMembers;
    std::vector<DevDepsVendorMember> m_VendorMembers;
    std::vector<std::string> m_ExportSymbols;
    bool m_IncludeRuntime = false;
};

struct DevDepsResult
{
    std::filesystem::path m_RuntimeLib; // `<cache_root>/dev-deps/dev-deps-<key32>.dll` or `.so`
    std::filesystem::path m_LinkInput;  // `.lib` import library on Windows, `.so` on Linux
    FileDigest m_RuntimeDigest{};       // verified keyed FileDigest of `runtime_lib`
    bool m_CacheHit = false;
    bool m_IncludesRuntime = false;
    std::vector<DevDepsShardArtifact> m_ExtraShards;
    std::string m_RuntimeDllStem; // DLL stem hosting `agni_runtime` when `m_IncludesRuntime` is true
};

// Reuses a MAC-verified cached dynamic dependency library from
// `<cache_root>/dev-deps/`, or links and publishes it atomically on a miss.
// Returns nullopt on any failure (caller falls back cleanly to static linking).
auto PrepareDevDeps(const Digest& secret, const DevDepsKeyInput& input, const std::vector<std::string>& exportSymbols,
                    const std::filesystem::path& runtimeObj, const std::filesystem::path& int128Archive,
                    const std::vector<std::string>& systemLinkArgs, const std::filesystem::path& cacheRoot,
                    const std::filesystem::path& stagingDir, StatIndex* statIndex, bool windowsOs,
                    std::size_t linkThreads, bool* spawnedLinker = nullptr) -> std::optional<DevDepsResult>;

// Sharded Windows variant for > k_DevDepsMaxExports (60,000) total exports:
// generates `.pre.lib` import libraries from each shard's `.def` first so mutual
// calls across shards link cleanly without restricting exports to `exeUndefs`.
auto PrepareDevDepsShardedWindows(const Digest& secret, const DevDepsKeyInput& combinedInput,
                                  const std::vector<DevDepsShardInput>& shards, const std::filesystem::path& runtimeObj,
                                  const std::filesystem::path& int128Archive,
                                  const std::vector<std::string>& systemLinkArgs,
                                  const std::filesystem::path& cacheRoot, const std::filesystem::path& stagingDir,
                                  StatIndex* statIndex, std::size_t linkThreads, std::size_t* spawnedLinkers = nullptr)
    -> std::optional<DevDepsResult>;

// Phase 8B: Windows dynamic-CRT linker overrides used symmetrically for BOTH
// `dev-deps-*.dll` and the `--dev-shared-deps` EXE when the captured link line
// defaults to static `libcmt`, so EXE and DLL always share a single
// process-wide dynamic UCRT heap and stdio table.
auto WindowsDevDepsDynamicCrtArgs() -> std::vector<std::string>;

} // namespace Agni
