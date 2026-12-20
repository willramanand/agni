#include "link/DevIndex.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/products.h"
#include "link/CacheFiles.hpp"
#include "link/CoffBytes.hpp"
#include "link/CoffInspection.hpp"
#include "link/DevDeps.hpp"
#include "link/DevPartition.hpp"
#include "link/LinkPlan.hpp"
#include "link/StdBundle.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view kDevDepsIdxHeader = "crux-dev-deps-idx-2\n";
constexpr std::size_t kDevDepsDataBloomBytes = 16384;  // 131,072 bits
constexpr std::size_t kDevDepsUndefBloomBytes =
    16384;  // 131,072 bits (Rules 3 & 4)
constexpr std::size_t kDevDepsIdxPayloadBytes =
    32U + kDevDepsDataBloomBytes + kDevDepsUndefBloomBytes;
constexpr std::size_t kDevDepsIdxTotalBytes =
    kDevDepsIdxHeader.size() + k_HashSize + kDevDepsIdxPayloadBytes;

Digest DevDepsIdxMac(const Digest& secret, std::string_view payload) {
  Hasher h(secret);
  h.Update("crux-dev-deps-idx-mac-2\n");
  h.Update(payload);
  return h.GetDigest();
}

void BloomAdd(std::uint8_t* bits, std::size_t num_bytes, std::string_view sym) {
  const Digest d = HashBytes(sym);
  const std::uint32_t mask = static_cast<std::uint32_t>(num_bytes * 8U - 1U);
  for (std::size_t k = 0; k < 5U; ++k) {
    const std::uint32_t w = link_internal::ReadLe32(d.data() + k * 4U) & mask;
    bits[w >> 3U] |= static_cast<std::uint8_t>(1U << (w & 7U));
  }
}

bool BloomMightContain(const std::uint8_t* bits, std::size_t num_bytes,
                       std::string_view sym) {
  const Digest d = HashBytes(sym);
  const std::uint32_t mask = static_cast<std::uint32_t>(num_bytes * 8U - 1U);
  for (std::size_t k = 0; k < 5U; ++k) {
    const std::uint32_t w = link_internal::ReadLe32(d.data() + k * 4U) & mask;
    if ((bits[w >> 3U] & static_cast<std::uint8_t>(1U << (w & 7U))) == 0U) {
      return false;
    }
  }
  return true;
}
}  // namespace

std::optional<DevDepsResult> TryDevDepsFastHitWindows(
    const Digest& secret, const DevDepsKeyInput& all_candidates_key,
    const std::vector<CoffSymbolSummary>& exe_objects,
    const fs::path& cache_root, StatIndex* stat_index) {
  if (cache_root.empty() || !SharedLinkAvailable()) {
    return std::nullopt;
  }
  if (all_candidates_key.vendor_members.empty() &&
      all_candidates_key.std_members.size() < kStdBundleMinObjects) {
    return std::nullopt;
  }
  if (!TryRequireNoLinks(cache_root, fs::path("dev-deps"),
                         "dev-deps cache directory")) {
    return std::nullopt;
  }
  const fs::path deps_dir = cache_root / "dev-deps";
  const std::string key32 =
      ToHex(DevDepsKey(secret, all_candidates_key)).substr(0, 32);
  const std::string idx_name = "idx-" + key32 + ".idx";
  if (!TryRequireNoLinks(deps_dir, fs::path(idx_name), "dev-deps fast index")) {
    return std::nullopt;
  }
  const fs::path idx_path = deps_dir / idx_name;
  if (!QueryFileStat(idx_path)) {
    return std::nullopt;
  }
  const auto read = ReadBounded(idx_path, kDevDepsIdxTotalBytes + 1U);
  if (read.m_Status != BoundedRead::Status::Ok ||
      read.m_Text.size() != kDevDepsIdxTotalBytes) {
    return std::nullopt;
  }
  const std::string_view sv(read.m_Text);
  if (!sv.starts_with(kDevDepsIdxHeader)) {
    return std::nullopt;
  }
  Digest recorded_mac{};
  std::memcpy(recorded_mac.data(), sv.data() + kDevDepsIdxHeader.size(),
              k_HashSize);
  const std::string_view payload =
      sv.substr(kDevDepsIdxHeader.size() + k_HashSize);
  if (!DigestEqual(recorded_mac, DevDepsIdxMac(secret, payload))) {
    return std::nullopt;
  }
  if (payload.substr(0, 32) != key32) {
    return std::nullopt;
  }
  const auto* data_bloom =
      reinterpret_cast<const std::uint8_t*>(payload.data() + 32U);
  const auto* undef_bloom = reinterpret_cast<const std::uint8_t*>(
      payload.data() + 32U + kDevDepsDataBloomBytes);
  // Zero-false-negative soundness check: if ANY EXE undef might collide with
  // DLL data or non-exportable code, or ANY EXE def might collide with DLL
  // undef, fall back to full scan.
  for (const auto& obj : exe_objects) {
    for (const auto& sym : obj.undefined) {
      if (BloomMightContain(data_bloom, kDevDepsDataBloomBytes, sym)) {
        return std::nullopt;
      }
    }
    for (const auto& sym : obj.defined_code) {
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym) &&
          BloomMightContain(undef_bloom, kDevDepsUndefBloomBytes, sym)) {
        return std::nullopt;
      }
    }
    for (const auto& sym : obj.defined_data) {
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym) &&
          BloomMightContain(undef_bloom, kDevDepsUndefBloomBytes, sym)) {
        return std::nullopt;
      }
    }
  }

  const std::string dll_name = "dev-deps-" + key32 + ".dll";
  const std::string lib_name = "dev-deps-" + key32 + ".lib";
  const std::string meta_name = key32 + ".sha";
  if (!TryRequireNoLinks(deps_dir, fs::path(dll_name),
                         "dev-deps shared library") ||
      !TryRequireNoLinks(deps_dir, fs::path(lib_name),
                         "dev-deps import library") ||
      !TryRequireNoLinks(deps_dir, fs::path(meta_name),
                         "dev-deps metadata file")) {
    return std::nullopt;
  }
  const fs::path dll_path = deps_dir / dll_name;
  const fs::path lib_path = deps_dir / lib_name;
  const fs::path meta_path = deps_dir / meta_name;
  if (!QueryFileStat(meta_path) || !QueryFileStat(dll_path) ||
      !QueryFileStat(lib_path)) {
    return std::nullopt;
  }
  const auto meta_read = ReadBounded(meta_path, kDevDepsMaxMetaBytes);
  if (meta_read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  const auto expected = ParseDevDepsMeta(secret, meta_read.m_Text);
  if (!expected || expected->implib.size == 0) {
    return std::nullopt;
  }
  auto verify_file = [&](const fs::path& path, const FileDigest& exp) {
    return MatchesCachedProduct(secret, stat_index, path, kDevDepsMaxBytes,
                                exp);
  };
  if (!verify_file(dll_path, expected->dll) ||
      !verify_file(lib_path, expected->implib)) {
    return std::nullopt;
  }
  std::error_code touch_ec;
  fs::last_write_time(meta_path, fs::file_time_type::clock::now(), touch_ec);
  return DevDepsResult{dll_path, lib_path, expected->dll, true, true};
}

void WriteDevDepsFastIndexWindows(
    const Digest& secret, const DevDepsKeyInput& all_candidates_key,
    const std::vector<DevDepsCandidate>& candidates,
    const fs::path& cache_root) {
  if (cache_root.empty()) {
    return;
  }
  if (!TryRequireNoLinks(cache_root, fs::path("dev-deps"),
                         "dev-deps cache directory")) {
    return;
  }
  const fs::path deps_dir = cache_root / "dev-deps";
  const std::string key32 =
      ToHex(DevDepsKey(secret, all_candidates_key)).substr(0, 32);
  const std::string idx_name = "idx-" + key32 + ".idx";
  if (!TryRequireNoLinks(deps_dir, fs::path(idx_name), "dev-deps fast index")) {
    return;
  }

  std::string payload(kDevDepsIdxPayloadBytes, '\0');
  std::memcpy(payload.data(), key32.data(), 32U);
  auto* data_bloom = reinterpret_cast<std::uint8_t*>(payload.data() + 32U);
  auto* undef_bloom = reinterpret_cast<std::uint8_t*>(payload.data() + 32U +
                                                      kDevDepsDataBloomBytes);
  for (const auto& c : candidates) {
    for (const auto& sym : c.symbols.defined_data) {
      BloomAdd(data_bloom, kDevDepsDataBloomBytes, sym);
      // Rule 4: EXE defining any non-CRT symbol also defined in DLL must miss
      // fast path.
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym)) {
        BloomAdd(undef_bloom, kDevDepsUndefBloomBytes, sym);
      }
    }
    for (const auto& sym : c.symbols.defined_code) {
      if (!IsExportableDevDepsSymbol(sym)) {
        BloomAdd(data_bloom, kDevDepsDataBloomBytes, sym);
      }
      // Rule 4: EXE defining any non-CRT code symbol also defined in DLL must
      // miss fast path.
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym)) {
        BloomAdd(undef_bloom, kDevDepsUndefBloomBytes, sym);
      }
    }
    for (const auto& sym : c.symbols.undefined) {
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym)) {
        BloomAdd(undef_bloom, kDevDepsUndefBloomBytes, sym);
      }
    }
  }
  const Digest mac = DevDepsIdxMac(secret, payload);
  std::string bytes;
  bytes.reserve(kDevDepsIdxTotalBytes);
  bytes.append(kDevDepsIdxHeader);
  bytes.append(reinterpret_cast<const char*>(mac.data()), k_HashSize);
  bytes.append(payload);

  const fs::path staged = deps_dir / ("." + idx_name + ".tmp-" +
                                      link_internal::BundleUniqueSuffix());
  // Best-effort fast-path index: failure only means next build runs exact COFF
  // scan.
  if (TryWriteWholeFile(staged, bytes)) {
    (void)link_internal::PublishBundleBestEffort(staged, deps_dir / idx_name);
  }
}

}  // namespace Agni
