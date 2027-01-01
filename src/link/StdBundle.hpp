#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Products.hpp"

namespace Agni
{

// Phase 4B: cached pre-archived unchanged `shipped_std` CGU bundle for fast O0
// dev linking.
constexpr std::size_t k_StdBundleMinObjects = 4;
constexpr std::uint64_t k_StdBundleMaxBytes = std::uint64_t{128} << 20U; // 128 MiB

struct StdBundleMember
{
    Digest m_CguKey{};
    Digest m_ProductDigest{};
    std::filesystem::path m_Path;
};

// Deterministic keyed bundle identity over target triple/arch + sorted
// (cgu_key, product_digest).
auto StdBundleKey(const Digest& secret, std::string_view triple, std::string_view arch,
                  const std::vector<StdBundleMember>& members) -> Digest;

// MAC-verified sidecar metadata for a cached stdlib bundle
// (`<bundle_key>.sha`), bound to the logical bundle key.
auto FormatStdBundleMeta(const Digest& secret, std::string_view key, const FileDigest& digest) -> std::string;
auto ParseStdBundleMeta(const Digest& secret, std::string_view key, std::string_view bytes)
    -> std::optional<FileDigest>;

// Writes a deterministic `!<arch>\n` archive in-process (no subprocess). When
// `coff_indexed` is true (Windows COFF), emits the First Linker Member (`/`)
// symbol index and returns nullopt if any member is BigObj, malformed, or
// carries `.CRT$` / `.drectve` sections (safe fallback to loose objects).
// Returns the archive's keyed `FileDigest` on success.
auto WriteStdBundleArchive(const Digest& secret, const std::vector<StdBundleMember>& members,
                           const std::filesystem::path& output, bool coffIndexed) -> std::optional<FileDigest>;

// Reuses a verified cached bundle from `<cache_root>/bundles/` (when
// `cache_root` is non-empty) or writes a deterministic bundle to
// `staging_output` (`--no-incremental`), returning the archive path or nullopt
// to fall back to individual objects.
auto PrepareStdBundle(const Digest& secret, std::string_view triple, std::string_view arch,
                      std::vector<StdBundleMember> members, const std::filesystem::path& cacheRoot,
                      const std::filesystem::path& stagingOutput, StatIndex* statIndex, bool coffIndexed,
                      bool* cacheHit = nullptr) -> std::optional<std::filesystem::path>;

} // namespace Agni
