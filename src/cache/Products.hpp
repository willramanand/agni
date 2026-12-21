#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni
{
class StatIndex;

// Keyed digest of a build product (object or executable): keyed BLAKE3 of
// "crux-file-1\n" + `bytes`. The domain prefix keeps a product digest from ever
// equalling a manifest MAC or key.
auto ProductDigest(const Digest& secret, std::string_view bytes) -> Digest;

struct FileDigest
{
    Digest m_Digest{};
    std::uint64_t m_Size = 0;
};

// Stream a regular file up to the byte limit, refusing links.
auto FileProductDigest(const Digest& secret, const std::filesystem::path& file, std::uint64_t limit)
    -> std::optional<FileDigest>;

// Use the request's stat index when available, otherwise hash the file
// directly. Both paths enforce the limit and compare the digest and size.
auto MatchesCachedProduct(const Digest& secret, StatIndex* statIndex, const std::filesystem::path& path,
                          std::uint64_t limit, const FileDigest& expected) -> bool;
} // namespace Agni
