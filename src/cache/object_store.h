#ifndef AGNI_SRC_CACHE_OBJECT_STORE_H_
#define AGNI_SRC_CACHE_OBJECT_STORE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "cache/products.h"

namespace crux {

// Verify the runtime bytes at their final or staging path before publishing a
// copied program.
bool matches_dev_runtime(const Digest& secret,
                         const std::filesystem::path& file,
                         const FileDigest& expected);
// The record the manifest keeps for an executable: keyed BLAKE3 of
// "crux-exe-1\n", the link identity (linker, environment, runtime, options),
// the CGU keys in link order and the executable's bytes. Any change to how or
// from what it would be linked changes the record, so a stale executable is
// relinked even when every object is reused. `product` (optional) gets the
// executable's file_product_digest from the same read (P2 b1).
std::optional<Digest> executable_record(const Digest& secret,
                                        std::string_view link_identity,
                                        const std::vector<Digest>& keys,
                                        const std::filesystem::path& executable,
                                        FileDigest* product = nullptr);

// One per CGU. Count attempted reads even if the candidate fails validation.
struct ObjectReads {
  uint64_t bytes_streamed = 0;
  bool digest_hit = false;
};

// The shared object store, `<cache root>/objects`. Names are key hex digits
// only.
class ObjectStore {
 public:
  ObjectStore(std::filesystem::path directory, const Digest& secret);
  [[nodiscard]] std::filesystem::path path(const Digest& key) const;
  // Whether the stored object for `key` is a regular file (not a link) of
  // exactly `size` bytes whose product_digest is `digest`. When `stat_index` is
  // provided and not bypassed, unchanged objects whose metadata (device, file
  // ID, size, mtime, ctime) matches a persisted MAC'd entry outside the
  // 2-second racily-clean mtime window are validated via `stat_index` without
  // re-reading the file; `--verify-incremental` (unless
  // `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1`) and
  // `AGNI_INTERNAL_NO_STAT_CACHE=1` bypass `stat_index` and force a full
  // streaming BLAKE3 re-hash.
  [[nodiscard]] bool get(const Digest& key, const Digest& digest, uint64_t size,
                         StatIndex* stat_index = nullptr,
                         ObjectReads* reads = nullptr) const;
  // Stores the object staged at `staged` (same volume, a unique per-build name)
  // for `key`. An entry that already verifies (get) is kept and `staged` stays
  // where it is; otherwise `staged` is renamed over the name (a damaged or
  // planted entry is replaced, never written through). Best effort: a failed
  // rename (another process holds the name open on Windows) leaves `staged` in
  // place. Returns where the object now is, for the link.
  std::filesystem::path put(const Digest& key,
                            const std::filesystem::path& staged,
                            const Digest& digest, uint64_t size) const;

 private:
  std::filesystem::path directory_;
  Digest secret_;
};

}  // namespace crux

#endif  // AGNI_SRC_CACHE_OBJECT_STORE_H_
