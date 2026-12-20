
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/digest.h"
#include "cache/products.h"
#include "cache/stdlib_cache.h"
#include "cache/stdlib_files.h"
#include "cache/stdlib_format.h"
#include "hash.hpp"
#include "platform/files.h"

namespace crux {

namespace fs = std::filesystem;

using stdlib_internal::atomic_publish_best_effort;
using stdlib_internal::hash_regular_file;
using stdlib_internal::stream_regular_file;
using stdlib_internal::touch_mtime_best_effort;
using stdlib_internal::unique_temp_suffix;
using stdlib_internal::write_and_publish_best_effort;

std::optional<FileDigest> StdlibCache::materialize_object(
    const Digest& cgu_key, const fs::path& local_dest,
    uint64_t* bytes_streamed) const {
  if (!enabled_) {
    return std::nullopt;
  }
  try {
    const std::string hex = to_hex(object_key(secret_, cgu_key));
    const fs::path shard = fs::path("obj") / hex.substr(0, 2);
    if (!check_dir_safe(shard)) {
      return std::nullopt;
    }
    const fs::path meta_file = root_ / shard / (hex + ".sha");
    const fs::path obj_file = root_ / shard / (hex + ".obj");
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(meta_file, ec)) || ec) {
      return std::nullopt;
    }
    const auto meta_read = ReadBounded(meta_file, std_cache_max_meta_bytes);
    if (meta_read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    const auto meta = parse_std_object_meta(secret_, meta_read.text);
    if (!meta) {
      return std::nullopt;
    }
    // Single-pass verified stream-copy into a unique staged file in
    // `local_dest.parent_path()`, eliminating both shared-inode hardlink
    // hazards across trust boundaries and any verify-then-copy TOCTOU.
    if (!fs::exists(local_dest.parent_path(), ec)) {
      ec.clear();
      fs::create_directories(local_dest.parent_path(), ec);
      if (ec) {
        return std::nullopt;
      }
    }
    const fs::path staged =
        local_dest.parent_path() /
        ("." + local_dest.filename().string() + ".std-" + unique_temp_suffix());
    const auto hashed = stream_regular_file(obj_file, meta->size, &secret_,
                                            &staged, bytes_streamed);
    if (!hashed || hashed->size != meta->size ||
        !DigestEqual(hashed->raw, meta->blake3)) {
      fs::remove(staged, ec);
      return std::nullopt;
    }
    if (!atomic_publish_best_effort(staged, local_dest)) {
      // Concurrent writer may have already published the exact same content at
      // `local_dest`.
      const auto existing = stream_regular_file(
          local_dest, meta->size, &secret_, nullptr, bytes_streamed);
      if (!existing || existing->size != meta->size ||
          !DigestEqual(existing->raw, meta->blake3)) {
        return std::nullopt;
      }
    }
    // Touch only `.sha` (1 syscall instead of 2): LRU group age uses max(mtime)
    // across files.
    touch_mtime_best_effort(meta_file);
    return FileDigest{hashed->product, meta->size};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void StdlibCache::publish_object(const Digest& cgu_key,
                                 const fs::path& local_object,
                                 uint64_t expected_size) const {
  if (!enabled_ || expected_size > std_cache_max_obj_bytes) {
    return;
  }
  try {
    const std::string hex = to_hex(object_key(secret_, cgu_key));
    const fs::path shard = fs::path("obj") / hex.substr(0, 2);
    if (!check_dir_safe(shard)) {
      return;
    }
    const fs::path dir = root_ / shard;
    const fs::path obj_file = dir / (hex + ".obj");
    const fs::path meta_file = dir / (hex + ".sha");
    // Skip redundant write only if an existing entry is valid AND its .obj
    // bytes hash to meta->blake3 (so a same-size corrupted .obj self-heals on
    // rebuild!).
    std::error_code ec;
    if (fs::is_regular_file(fs::symlink_status(meta_file, ec)) && !ec &&
        fs::is_regular_file(fs::symlink_status(obj_file, ec)) && !ec &&
        fs::file_size(obj_file, ec) == expected_size && !ec) {
      const auto meta_read = ReadBounded(meta_file, std_cache_max_meta_bytes);
      if (meta_read.status == BoundedRead::kOk) {
        if (const auto meta = parse_std_object_meta(secret_, meta_read.text);
            meta && meta->size == expected_size) {
          const auto existing =
              hash_regular_file(obj_file, expected_size, nullptr);
          if (existing && existing->size == expected_size &&
              DigestEqual(existing->raw, meta->blake3)) {
            return;
          }
        }
      }
    }
    fs::create_directories(dir, ec);
    if (ec) {
      return;
    }
    const fs::path staged_obj =
        dir / ("." + hex + ".obj.tmp-" + unique_temp_suffix());
    const auto hashed =
        stream_regular_file(local_object, expected_size, nullptr, &staged_obj);
    if (!hashed || hashed->size != expected_size) {
      fs::remove(staged_obj, ec);
      return;
    }
    if (!atomic_publish_best_effort(staged_obj, obj_file)) {
      return;
    }
    const std::string meta_text = format_std_object_meta(
        secret_, StdObjectMeta{expected_size, hashed->raw});
    if (write_and_publish_best_effort(meta_file, meta_text)) {
      const uint64_t budget = resolve_stdlib_cache_max_bytes();
      if (budget > 0) {
        const uint64_t threshold = std::min<uint64_t>(
            std::max<uint64_t>(budget / 4, uint64_t{64} << 10),
            uint64_t{4} << 20);
        const uint64_t acc =
            written_bytes_.fetch_add(expected_size, std::memory_order_relaxed) +
            expected_size;
        if (acc >= threshold) {
          written_bytes_.store(0, std::memory_order_relaxed);
          maybe_trim();
        }
      }
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort global cache
    // Best effort: never fail a build on global cache contention or
    // permissions.
  }
}

std::optional<std::vector<std::string>> StdlibCache::get_callees(
    const Digest& base_key) const {
  if (!enabled_) {
    return std::nullopt;
  }
  try {
    const std::string hex = to_hex(object_key(secret_, base_key));
    const fs::path shard = fs::path("copy") / hex.substr(0, 2);
    if (!check_dir_safe(shard)) {
      return std::nullopt;
    }
    const fs::path file = root_ / shard / (hex + ".callees");
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
      return std::nullopt;
    }
    const auto read = ReadBounded(file, std_cache_max_callees_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    auto parsed =
        parse_std_callees(secret_, read.text, std_cache_max_callees_bytes);
    if (parsed) {
      touch_mtime_best_effort(file);
    }
    return parsed;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void StdlibCache::publish_callees(
    const Digest& base_key, const std::vector<std::string>& callees) const {
  if (!enabled_) {
    return;
  }
  try {
    for (size_t i = 0; i < callees.size(); ++i) {
      if (callees[i].empty() || callees[i].find('\n') != std::string::npos ||
          (i > 0 && !(callees[i - 1] < callees[i]))) {
        return;
      }
    }
    const std::string text = format_std_callees(secret_, callees);
    if (text.size() > std_cache_max_callees_bytes) {
      return;
    }
    const std::string hex = to_hex(object_key(secret_, base_key));
    const fs::path shard = fs::path("copy") / hex.substr(0, 2);
    if (!check_dir_safe(shard)) {
      return;
    }
    const fs::path file = root_ / shard / (hex + ".callees");
    std::error_code ec;
    if (fs::is_regular_file(fs::symlink_status(file, ec)) && !ec) {
      const auto existing = ReadBounded(file, text.size() + 1);
      if (existing.status == BoundedRead::kOk && existing.text == text) {
        return;
      }
    }
    (void)write_and_publish_best_effort(file, text);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch):
                                     // best-effort callees cache
                                     // Best effort.
  }
}

}  // namespace crux
