#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"

namespace Agni
{

// Phase 3A: persisted, MAC-verified stat-index (`<cache_root>/stat-index.v1`)
// for fast unchanged-file digest validation. Strictly bypassed under
// `--verify-incremental` or `AGNI_INTERNAL_NO_STAT_CACHE=1`, and guarded by a
// 2-second racily-clean window on both record and lookup.
constexpr size_t k_StatIndexEntryLimit = 65536;
constexpr size_t k_StatIndexMaxBytes = size_t{8} << 20U;      // 8 MiB
constexpr int64_t k_StatIndexRacilyCleanNs = 2'000'000'000LL; // 2 seconds

struct StatIndexEntry
{
    std::string m_Path; // normalized UTF-8 path key
    FileStatMeta m_Stat{};
    Digest m_Blake3Digest{};  // raw unkeyed BLAKE3 of file bytes
    Digest m_ProductDigest{}; // keyed BLAKE3 of "crux-file-1\n" + file bytes
    auto operator==(const StatIndexEntry&) const -> bool = default;
};

// Returns true when stat caching must be bypassed (`--verify-incremental` or
// `AGNI_INTERNAL_NO_STAT_CACHE=1`).
auto StatIndexBypassed() -> bool;

// Pure formatting and strict MAC-verified parsing for `stat-index.v1`
// (unit-tested).
auto FormatStatIndex(const Digest& secret, const std::vector<StatIndexEntry>& entries,
                     size_t maxBytes = k_StatIndexMaxBytes) -> std::optional<std::string>;
auto ParseStatIndex(const Digest& secret, std::string_view bytes, size_t maxBytes = k_StatIndexMaxBytes)
    -> std::optional<std::vector<StatIndexEntry>>;

class StatIndex
{
public:
    StatIndex(const Digest& secret, std::filesystem::path file, bool bypass = false);
    ~StatIndex() = default;
    StatIndex(const StatIndex&) = delete;
    auto operator=(const StatIndex&) -> StatIndex& = delete;

    [[nodiscard]]
    auto Bypassed() const -> bool
    {
        return m_Bypass;
    }
    // Thread-safe keyed `product_digest` lookup with 2s racily-clean guard and
    // BLAKE3 fallback. Optional per-caller accumulator counts bytes fed to BLAKE3
    // once, even for a dual hash.
    auto ProductDigestOf(const std::filesystem::path& file, uint64_t limit, bool* hit = nullptr,
                         uint64_t* streamed = nullptr) -> std::optional<FileDigest>;
    // Stat-only cache lookup (read-only): returns a cached regular-file digest
    // iff `!bypass_`, current stat matches a recorded clean entry outside the
    // 2-second racily-clean window.
    auto CachedProductDigest(const std::filesystem::path& file, uint64_t limit,
                             std::optional<FileStatMeta>* observedStat = nullptr) const -> std::optional<FileDigest>;
    // Records an already-verified file digest into the stat index after matching
    // pre/post stats.
    void SeedIfClean(const std::filesystem::path& file, const std::optional<FileStatMeta>& stBefore,
                     std::string_view bytes, const Digest& productDigest);
    // Thread-safe raw unkeyed BLAKE3 hex lookup with 2s racily-clean guard and
    // BLAKE3 fallback.
    auto RawFingerprintOf(const std::filesystem::path& file, uint64_t limit = k_ObjectSizeLimit, bool* hit = nullptr)
        -> std::optional<std::string>;
    // Atomically persists `<cache_root>/stat-index.v1` when dirty and not
    // bypassed (best effort).
    void Save() const;
    [[nodiscard]]
    auto Size() const -> size_t;

private:
    struct DualResult
    {
        uint64_t m_Size = 0;
        Digest m_Raw{};
        Digest m_Product{};
    };
    auto Resolve(const std::filesystem::path& file, uint64_t limit, bool* hit, uint64_t* bytesStreamed = nullptr)
        -> std::optional<DualResult>;

    Digest m_Secret{};
    std::filesystem::path m_File;
    bool m_Bypass = false;
    mutable std::shared_mutex m_Mu;
    std::unordered_map<std::string, StatIndexEntry> m_Entries;
    bool m_Dirty = false;
};

} // namespace Agni
