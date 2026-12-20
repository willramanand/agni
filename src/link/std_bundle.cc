#include "link/std_bundle.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "base/digest.h"
#include "base/hash.h"
#include "cache/products.h"
#include "link/cache_files.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "platform/files.h"

namespace crux {
namespace fs = std::filesystem;

std::optional<fs::path> PrepareStdBundle(
    const Digest& secret, std::string_view triple, std::string_view arch,
    std::vector<StdBundleMember> members, const fs::path& cache_root,
    const fs::path& staging_output, StatIndex* stat_index, bool coff_indexed,
    bool* cache_hit) {
  if (cache_hit) {
    *cache_hit = false;
  }
  if (members.size() < kStdBundleMinObjects) {
    return std::nullopt;
  }
  if (EnvironmentValue("AGNI_INTERNAL_STD_BUNDLE") ==
      std::optional<std::string>("off")) {
    return std::nullopt;
  }
  std::sort(members.begin(), members.end(),
            [](const StdBundleMember& a, const StdBundleMember& b) {
              if (a.cgu_key != b.cgu_key) {
                return a.cgu_key < b.cgu_key;
              }
              return a.product_digest < b.product_digest;
            });
  if (cache_root.empty()) {
    if (!WriteStdBundleArchive(secret, members, staging_output, coff_indexed)) {
      std::error_code ec;
      fs::remove(staging_output, ec);
      return std::nullopt;
    }
    return staging_output;
  }

  try {
    RequireNoLinks(cache_root, fs::path("bundles"), "bundle cache directory");
    const fs::path bundles_dir = cache_root / "bundles";
    std::error_code ec;
    const auto dir_st = fs::symlink_status(bundles_dir, ec);
    if (!ec && fs::exists(dir_st) && !fs::is_directory(dir_st)) {
      return std::nullopt;
    }
    if (ec || !fs::exists(dir_st)) {
      ec.clear();
      fs::create_directories(bundles_dir, ec);
      if (ec) {
        return std::nullopt;
      }
    }
    RequireNoLinks(cache_root, fs::path("bundles"), "bundle cache directory");

    const std::string hex = ToHex(StdBundleKey(secret, triple, arch, members));
    const std::string bundle_name = hex + (coff_indexed ? ".lib" : ".a");
    const std::string meta_name = hex + ".sha";
    RequireNoLinks(bundles_dir, fs::path(bundle_name), "bundle cache file");
    RequireNoLinks(bundles_dir, fs::path(meta_name), "bundle metadata file");
    fs::path bundle_path = bundles_dir / bundle_name;
    const fs::path meta_path = bundles_dir / meta_name;

    auto verify_existing = [&](const FileDigest& expected) -> bool {
      if (!QueryFileStat(bundle_path)) {
        return false;
      }

      return MatchesCachedProduct(secret, stat_index, bundle_path,
                                  kStdBundleMaxBytes, expected);
    };

    if (QueryFileStat(meta_path)) {
      const auto meta_read = ReadBounded(meta_path, kStdBundleMaxMetaBytes);
      if (meta_read.status == BoundedRead::kOk) {
        if (const auto expected = ParseStdBundleMeta(secret, meta_read.text);
            expected && verify_existing(*expected)) {
          if (cache_hit) {
            *cache_hit = true;
          }
          return bundle_path;
        }
      }
    }

    const std::string suffix = link_internal::BundleUniqueSuffix();
    const fs::path staged_bundle = bundles_dir / ("." + hex + ".tmp-" + suffix);
    const auto written =
        WriteStdBundleArchive(secret, members, staged_bundle, coff_indexed);
    if (!written) {
      fs::remove(staged_bundle, ec);
      return std::nullopt;
    }
    if (!link_internal::PublishBundleBestEffort(staged_bundle, bundle_path)) {
      if (verify_existing(*written)) {
        return bundle_path;
      }
      if (WriteStdBundleArchive(secret, members, staging_output,
                                coff_indexed)) {
        return staging_output;
      }
      return std::nullopt;
    }
    const fs::path staged_meta =
        bundles_dir / ("." + hex + ".sha.tmp-" + suffix);
    const std::string meta_text = FormatStdBundleMeta(secret, *written);
    try {
      WriteWholeFile(staged_meta, meta_text);
      (void)link_internal::PublishBundleBestEffort(staged_meta, meta_path);
    } catch (const std::exception&) {
      fs::remove(staged_meta, ec);
    }
    return bundle_path;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
