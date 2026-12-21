#include "cache/ObjectStore.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/ProductStream.hpp"
#include "cache/Products.hpp"
#include "cache/RecordFields.hpp"
#include "cache/StatIndex.hpp"

#ifdef _WIN32
#include <chrono>
#include <thread>
#endif

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::HashField;
using CacheInternal::StreamFile;

auto MatchesDevRuntime(const Digest& secret, const Fs::path& file, const FileDigest& expected) -> bool
{
    constexpr uint64_t k_MaxBytes = uint64_t{512} << 20U;
    const auto k_Actual = FileProductDigest(secret, file, k_MaxBytes);
    return k_Actual && k_Actual->m_Size == expected.m_Size && DigestEqual(k_Actual->m_Digest, expected.m_Digest);
}
auto ExecutableRecord(const Digest& secret, std::string_view linkIdentity, const std::vector<Digest>& keys,
                      const Fs::path& executable, FileDigest* product) -> std::optional<Digest>
{
    Hasher hasher(secret);
    hasher.Update("crux-exe-1\n");
    HashField(hasher, linkIdentity);
    HashField(hasher, std::to_string(keys.size()));
    for (const auto& key : keys)
    {
        HashField(hasher, key);
    }
    Hasher file(secret);
    file.Update("crux-file-1\n");
    // No size limit: a large executable must not fail every build.
    const auto k_Streamed = StreamFile(hasher, executable, UINT64_MAX, product ? &file : nullptr);
    if (!k_Streamed)
    {
        return std::nullopt;
    }
    if (product)
    {
        *product = FileDigest{file.GetDigest(), k_Streamed->m_Size};
    }
    return hasher.GetDigest();
}

ObjectStore::ObjectStore(Fs::path directory, const Digest& secret) : m_Directory(std::move(directory)), m_Secret(secret)
{
}
auto ObjectStore::ObjectPath(const Digest& key) const -> Fs::path
{
    return m_Directory / (ToHex(key) + ".o");
}
auto ObjectStore::Get(const Digest& key, const Digest& digest, uint64_t size, StatIndex* statIndex,
                      ObjectReads* reads) const -> bool
{
    const auto k_File = ObjectPath(key);
    auto* bytes = reads ? &reads->m_BytesStreamed : nullptr;
    // Stat-index fast path (Phase 3A): when `stat_index` is active (disabled
    // under
    // `--verify-incremental` unless `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1`, or
    // under `AGNI_INTERNAL_NO_STAT_CACHE=1`), unchanged objects whose `(dev,
    // file_id, size, mtime, ctime)` matches a MAC'd entry outside the 2-second
    // racily-clean window skip re-reading the file.
    if (statIndex && !statIndex->Bypassed())
    {
        const auto k_Got = statIndex->ProductDigestOf(k_File, size, reads ? &reads->m_DigestHit : nullptr, bytes);
        return k_Got && k_Got->m_Size == size && DigestEqual(k_Got->m_Digest, digest);
    }
    // Full streaming verification (used when `stat_index` is null or bypassed,
    // e.g. under
    // `--verify-incremental` or `ObjectStore::put`): reads at most `size + 1`
    // bytes of a regular non-link file and compares the keyed BLAKE3
    // `product_digest` against the MAC'd manifest.
    Hasher hasher(m_Secret);
    hasher.Update("crux-file-1\n");
    const auto k_Streamed = StreamFile(hasher, k_File, size, nullptr, bytes);
    if (!k_Streamed || k_Streamed->m_Size != size || k_Streamed->m_More)
    {
        return false;
    }
    return DigestEqual(hasher.GetDigest(), digest);
}
auto ObjectStore::Put(const Digest& key, const Fs::path& staged, const Digest& digest, uint64_t size) const -> Fs::path
{
    if (Get(key, digest, size))
    {
        return staged;
    }
    std::error_code error;
    const auto k_Destination = ObjectPath(key);
    // Windows: replacing a file another process holds open (an on-access scanner
    // reading a just written entry, or a concurrent build linking from it) fails
    // with ERROR_ACCESS_DENIED for as long as the handle lives. Scanner handles
    // are short-lived, so a few short retries replace a damaged entry; a lasting
    // holder still leaves the object in staging (best effort, no error).
    for (int attempt = 0;; ++attempt)
    {
        Fs::rename(staged, k_Destination, error);
        if (!error || attempt == 7)
        {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#else
        break;
#endif
    }
    return error ? staged : k_Destination;
}

} // namespace Agni
