#ifndef AGNI_SRC_CACHE_STDLIB_FILES_H_
#define AGNI_SRC_CACHE_STDLIB_FILES_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "base/Digest.hpp"

namespace Agni::stdlib_internal {

std::string UniqueTempSuffix();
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

std::optional<DualHash> StreamRegularFile(
    const std::filesystem::path& file, uint64_t limit,
    const Digest* product_secret,
    const std::filesystem::path* copy_to = nullptr,
    uint64_t* bytes_streamed = nullptr);
std::optional<DualHash> HashRegularFile(const std::filesystem::path& file,
                                        uint64_t limit,
                                        const Digest* product_secret);
bool AtomicPublishBestEffort(const std::filesystem::path& staged,
                             const std::filesystem::path& destination);
bool WriteAndPublishBestEffort(const std::filesystem::path& destination,
                               const std::string& content);
void TouchMtimeBestEffort(const std::filesystem::path& file);
std::optional<std::string> ReadRegularFileBounded(
    const std::filesystem::path& file, size_t limit);

}  // namespace Agni::stdlib_internal

#endif  // AGNI_SRC_CACHE_STDLIB_FILES_H_
