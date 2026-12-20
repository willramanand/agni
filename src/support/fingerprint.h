#ifndef AGNI_SRC_SUPPORT_FINGERPRINT_H_
#define AGNI_SRC_SUPPORT_FINGERPRINT_H_

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace crux {

// Two FNV-1a lanes: a deterministic partition parameter (CGU buckets, D36), not
// a security hash.
std::pair<uint64_t, uint64_t> fnv_pair(std::string_view text);
// BLAKE3 of `text` as 64 lower-case hex digits (base/hash.h, D39): content
// identity for caches.
std::string fingerprint(std::string_view text);
// fingerprint() of a file's bytes, streamed (no size limit); returns an error
// string if it cannot be read.
[[nodiscard]] std::expected<std::string, std::string> try_file_fingerprint(
    const std::filesystem::path& path);
// fingerprint() of a file's bytes, streamed (no size limit); throws if it
// cannot be read.
std::string file_fingerprint(const std::filesystem::path& path);
// Legacy variable-width spelling persisted in agni.lock (format_version 1); do
// not change.
std::string lock_fingerprint(const std::string& text);

}  // namespace crux

#endif  // AGNI_SRC_SUPPORT_FINGERPRINT_H_
