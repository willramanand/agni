#ifndef AGNI_SRC_LINK_STD_BUNDLE_H_
#define AGNI_SRC_LINK_STD_BUNDLE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/products.h"

namespace Agni {

// Phase 4B: cached pre-archived unchanged `shipped_std` CGU bundle for fast O0
// dev linking.
constexpr std::size_t kStdBundleMinObjects = 4;
constexpr std::uint64_t kStdBundleMaxBytes = std::uint64_t{128}
                                             << 20;  // 128 MiB

struct StdBundleMember {
  Digest cgu_key{};
  Digest product_digest{};
  std::filesystem::path path;
};

// Deterministic keyed bundle identity over target triple/arch + sorted
// (cgu_key, product_digest).
Digest StdBundleKey(const Digest& secret, std::string_view triple,
                    std::string_view arch,
                    const std::vector<StdBundleMember>& members);

// MAC-verified sidecar metadata for a cached stdlib bundle
// (`<bundle_key>.sha`).
std::string FormatStdBundleMeta(const Digest& secret, const FileDigest& digest);
std::optional<FileDigest> ParseStdBundleMeta(const Digest& secret,
                                             std::string_view bytes);

// Writes a deterministic `!<arch>\n` archive in-process (no subprocess). When
// `coff_indexed` is true (Windows COFF), emits the First Linker Member (`/`)
// symbol index and returns nullopt if any member is BigObj, malformed, or
// carries `.CRT$` / `.drectve` sections (safe fallback to loose objects).
// Returns the archive's keyed `FileDigest` on success.
std::optional<FileDigest> WriteStdBundleArchive(
    const Digest& secret, const std::vector<StdBundleMember>& members,
    const std::filesystem::path& output, bool coff_indexed);

// Reuses a verified cached bundle from `<cache_root>/bundles/` (when
// `cache_root` is non-empty) or writes a deterministic bundle to
// `staging_output` (`--no-incremental`), returning the archive path or nullopt
// to fall back to individual objects.
std::optional<std::filesystem::path> PrepareStdBundle(
    const Digest& secret, std::string_view triple, std::string_view arch,
    std::vector<StdBundleMember> members,
    const std::filesystem::path& cache_root,
    const std::filesystem::path& staging_output, StatIndex* stat_index,
    bool coff_indexed, bool* cache_hit = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_LINK_STD_BUNDLE_H_
