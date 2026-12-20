#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace Agni
{

// Two FNV-1a lanes: a deterministic partition parameter (CGU buckets, D36), not
// a security hash.
auto FnvPair(std::string_view text) -> std::pair<uint64_t, uint64_t>;
// BLAKE3 of `text` as 64 lower-case hex digits (base/hash.h, D39): content
// identity for caches.
auto Fingerprint(std::string_view text) -> std::string;
// fingerprint() of a file's bytes, streamed (no size limit); returns an error
// string if it cannot be read.
[[nodiscard]]
auto TryFileFingerprint(const std::filesystem::path& path) -> std::expected<std::string, std::string>;
// Legacy variable-width spelling persisted in agni.lock (format_version 1); do
// not change.
auto LockFingerprint(const std::string& text) -> std::string;

} // namespace Agni
