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

namespace Agni {

namespace fs = std::filesystem;

using cache_internal::HashField;
using cache_internal::StreamFile;

bool MatchesDevRuntime(const Digest& secret, const fs::path& file,
                       const FileDigest& expected) {
  constexpr uint64_t kMaxBytes = uint64_t{512} << 20;
  const auto actual = FileProductDigest(secret, file, kMaxBytes);
  return actual && actual->size == expected.size &&
         DigestEqual(actual->digest, expected.digest);
}
std::optional<Digest> ExecutableRecord(const Digest& secret,
                                       std::string_view link_identity,
                                       const std::vector<Digest>& keys,
                                       const fs::path& executable,
                                       FileDigest* product) {
  Hasher hasher(secret);
  hasher.Update("crux-exe-1\n");
  HashField(hasher, link_identity);
  HashField(hasher, std::to_string(keys.size()));
  for (const auto& key : keys) {
    HashField(hasher, key);
  }
  Hasher file(secret);
  file.Update("crux-file-1\n");
  // No size limit: a large executable must not fail every build.
  const auto streamed =
      StreamFile(hasher, executable, UINT64_MAX, product ? &file : nullptr);
  if (!streamed) {
    return std::nullopt;
  }
  if (product) {
    *product = FileDigest{file.GetDigest(), streamed->size};
  }
  return hasher.GetDigest();
}

ObjectStore::ObjectStore(fs::path directory, const Digest& secret)
    : directory_(std::move(directory)), secret_(secret) {}
fs::path ObjectStore::ObjectPath(const Digest& key) const {
  return directory_ / (ToHex(key) + ".o");
}
bool ObjectStore::Get(const Digest& key, const Digest& digest, uint64_t size,
                      StatIndex* stat_index, ObjectReads* reads) const {
  const auto file = ObjectPath(key);
  auto* bytes = reads ? &reads->bytes_streamed : nullptr;
  // Stat-index fast path (Phase 3A): when `stat_index` is active (disabled
  // under
  // `--verify-incremental` unless `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1`, or
  // under `AGNI_INTERNAL_NO_STAT_CACHE=1`), unchanged objects whose `(dev,
  // file_id, size, mtime, ctime)` matches a MAC'd entry outside the 2-second
  // racily-clean window skip re-reading the file.
  if (stat_index && !stat_index->Bypassed()) {
    const auto got = stat_index->ProductDigestOf(
        file, size, reads ? &reads->digest_hit : nullptr, bytes);
    return got && got->size == size && DigestEqual(got->digest, digest);
  }
  // Full streaming verification (used when `stat_index` is null or bypassed,
  // e.g. under
  // `--verify-incremental` or `ObjectStore::put`): reads at most `size + 1`
  // bytes of a regular non-link file and compares the keyed BLAKE3
  // `product_digest` against the MAC'd manifest.
  Hasher hasher(secret_);
  hasher.Update("crux-file-1\n");
  const auto streamed = StreamFile(hasher, file, size, nullptr, bytes);
  if (!streamed || streamed->size != size || streamed->more) {
    return false;
  }
  return DigestEqual(hasher.GetDigest(), digest);
}
fs::path ObjectStore::Put(const Digest& key, const fs::path& staged,
                          const Digest& digest, uint64_t size) const {
  if (Get(key, digest, size)) {
    return staged;
  }
  std::error_code error;
  const auto destination = ObjectPath(key);
  // Windows: replacing a file another process holds open (an on-access scanner
  // reading a just written entry, or a concurrent build linking from it) fails
  // with ERROR_ACCESS_DENIED for as long as the handle lives. Scanner handles
  // are short-lived, so a few short retries replace a damaged entry; a lasting
  // holder still leaves the object in staging (best effort, no error).
  for (int attempt = 0;; ++attempt) {
    fs::rename(staged, destination, error);
    if (!error || attempt == 7) {
      break;
    }
#ifdef _WIN32
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
#else
    break;
#endif
  }
  return error ? staged : destination;
}

}  // namespace Agni
