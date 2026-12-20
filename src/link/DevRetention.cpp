#include "link/DevRetention.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni {
namespace fs = std::filesystem;

namespace link_internal {
namespace {
constexpr std::size_t kDevDepsCacheMaxEntries = 8;
constexpr std::uint64_t kDevDepsCacheMaxTotalBytes = std::uint64_t{512}
                                                     << 20U;  // 512 MiB

std::optional<std::string> ExtractDevDepsGroupKey(std::string_view fname) {
  if (fname.empty() || fname.front() == '.') {
    return std::nullopt;
  }
  auto is_hex32 = [](std::string_view s) {
    if (s.size() != 32U) {
      return false;
    }
    for (const char c : s) {
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
        return false;
      }
    }
    return true;
  };
  if (fname.starts_with("dev-deps-") &&
      (fname.ends_with(".dll") || fname.ends_with(".lib"))) {
    const auto k = fname.substr(9, fname.size() - 13);
    return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
  }
  if (fname.starts_with("libdevdeps-") && fname.ends_with(".so")) {
    const auto k = fname.substr(11, fname.size() - 14);
    return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
  }
  if (fname.starts_with("idx-") && fname.ends_with(".idx")) {
    const auto k = fname.substr(4, fname.size() - 8);
    return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
  }
  if (fname.ends_with(".sha")) {
    const auto k = fname.substr(0, fname.size() - 4);
    return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
  }
  return std::nullopt;
}
}  // namespace
void TrimDevDepsCache(const fs::path& deps_dir, std::string_view keep_key32) {
  struct Group {
    std::string key;
    std::vector<fs::path> files;
    std::uint64_t total_bytes = 0;
    fs::file_time_type newest{};
    bool has_time = false;
  };
  std::unordered_map<std::string, Group> by_key;
  std::uint64_t grand_total = 0;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(deps_dir, ec)) {
    if (ec) {
      break;
    }
    std::error_code st_ec;
    if (!entry.is_regular_file(st_ec) || st_ec) {
      continue;
    }
    const std::string fname = entry.path().filename().string();
    const auto key = ExtractDevDepsGroupKey(fname);
    if (!key) {
      continue;
    }
    const auto sz = entry.file_size(st_ec);
    const std::uint64_t fsize = st_ec ? 0 : static_cast<std::uint64_t>(sz);
    st_ec.clear();
    const auto mt = entry.last_write_time(st_ec);
    auto& g = by_key[*key];
    g.key = *key;
    g.files.push_back(entry.path());
    g.total_bytes += fsize;
    grand_total += fsize;
    if (!st_ec && (!g.has_time || mt > g.newest)) {
      g.newest = mt;
      g.has_time = true;
    }
  }
  if (by_key.size() <= kDevDepsCacheMaxEntries &&
      grand_total <= kDevDepsCacheMaxTotalBytes) {
    return;
  }
  std::vector<Group> victims;
  victims.reserve(by_key.size());
  for (auto& [k, g] : by_key) {
    if (k != keep_key32) {
      victims.push_back(std::move(g));
    }
  }
  std::sort(victims.begin(), victims.end(), [](const Group& a, const Group& b) {
    if (a.has_time != b.has_time) {
      return !a.has_time;
    }
    if (a.newest != b.newest) {
      return a.newest < b.newest;
    }
    return a.key < b.key;
  });
  std::size_t remaining_groups = by_key.size();
  for (const auto& v : victims) {
    if (remaining_groups <= kDevDepsCacheMaxEntries &&
        grand_total <= kDevDepsCacheMaxTotalBytes) {
      break;
    }
    bool any_removed = false;
    for (const auto& f : v.files) {
      std::error_code rm_ec;
      if (fs::remove(f, rm_ec) && !rm_ec) {
        any_removed = true;
      }
    }
    if (any_removed) {
      grand_total =
          grand_total > v.total_bytes ? grand_total - v.total_bytes : 0;
      if (remaining_groups > 0) {
        --remaining_groups;
      }
    }
  }
}
}  // namespace link_internal

}  // namespace Agni
