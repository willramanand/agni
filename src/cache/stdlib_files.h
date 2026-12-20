#ifndef AGNI_SRC_CACHE_STDLIB_FILES_H_
#define AGNI_SRC_CACHE_STDLIB_FILES_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "base/digest.h"

namespace crux::stdlib_internal {

std::string unique_temp_suffix();
// Streams a regular file (without following links) up to `limit` bytes,
// computing unkeyed BLAKE3, optionally a keyed `product_digest`, and optionally
// writing the exact streamed bytes to `copy_to` (an exclusively created staged
// file) in a single pass — eliminating any verify-then-copy TOCTOU. Returns
// nullopt if non-regular, unreadable, larger than `limit`, or write fails.
struct DualHash {
  uint64_t size = 0;
  Digest raw{};
  Digest product{};
};

std::optional<DualHash> stream_regular_file(
    const std::filesystem::path& file, uint64_t limit,
    const Digest* product_secret,
    const std::filesystem::path* copy_to = nullptr,
    uint64_t* bytes_streamed = nullptr);
std::optional<DualHash> hash_regular_file(const std::filesystem::path& file,
                                          uint64_t limit,
                                          const Digest* product_secret);
bool atomic_publish_best_effort(const std::filesystem::path& staged,
                                const std::filesystem::path& destination);
bool write_and_publish_best_effort(const std::filesystem::path& destination,
                                   const std::string& content);
void touch_mtime_best_effort(const std::filesystem::path& file);
std::optional<std::string> read_regular_file_bounded(
    const std::filesystem::path& file, size_t limit);

}  // namespace crux::stdlib_internal

#endif  // AGNI_SRC_CACHE_STDLIB_FILES_H_
