#ifndef AGNI_SRC_CACHE_PRODUCTS_H_
#define AGNI_SRC_CACHE_PRODUCTS_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

#include "base/digest.h"
#include "platform/file_stat.h"

namespace crux {
class StatIndex;

// Keyed digest of a build product (object or executable): keyed BLAKE3 of
// "crux-file-1\n" + `bytes`. The domain prefix keeps a product digest from ever
// equalling a manifest MAC or key.
Digest product_digest(const Digest& secret, std::string_view bytes);

struct FileDigest {
  Digest digest{};
  std::uint64_t size = 0;
};

// Stream a regular file up to the byte limit, refusing links.
std::optional<FileDigest> file_product_digest(const Digest& secret,
                                              const std::filesystem::path& file,
                                              std::uint64_t limit);

// Constant-time equality (MAC and digest comparisons).
bool digest_equal(const Digest& a, const Digest& b);

// Queries regular-file metadata (refusing symlinks, directories, and mount
// points).
std::optional<FileStatMeta> query_file_stat(const std::filesystem::path& file);

// Use the request's stat index when available, otherwise hash the file
// directly. Both paths enforce the limit and compare the digest and size.
bool MatchesCachedProduct(const Digest& secret, StatIndex* stat_index,
                          const std::filesystem::path& path,
                          std::uint64_t limit, const FileDigest& expected);
}  // namespace crux

#endif  // AGNI_SRC_CACHE_PRODUCTS_H_
