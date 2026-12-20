#include "cache/manifest.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/hash.h"
#include "cache/record_fields.h"
#include "platform/files.h"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::kHexSize;
using cache_internal::ParseHex;
using cache_internal::ParseSize;

namespace {

constexpr std::string_view kManifestHeader = "crux-cgu-manifest 4\n";
constexpr std::string_view kManifestMacDomain = "crux-cgu-manifest-mac-1\n";
Digest ManifestMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(kManifestMacDomain).Update(body);
  return hasher.GetDigest();
}
struct DigestHash {
  size_t operator()(const Digest& d) const noexcept {
    size_t h = 0;
    for (size_t i = 0; i < sizeof(size_t) && i < d.size(); ++i) {
      h = (h << 8) | d[i];
    }
    return h;
  }
};

}  // namespace

std::optional<std::string> FormatManifest(const Digest& secret,
                                          const Manifest& manifest) {
  if (manifest.cgus.size() > kManifestEntryLimit) {
    return std::nullopt;
  }
  std::string body;
  body.reserve(manifest.cgus.size() * (4 + 2 * kHexSize + 16) + 4 + kHexSize +
               1);
  for (const auto& entry : manifest.cgus) {
    body += "cgu " + ToHex(entry.key) + ' ' + ToHex(entry.digest) + ' ' +
            std::to_string(entry.size) + '\n';
  }
  body += "exe " + ToHex(manifest.executable) + '\n';
  return std::string(kManifestHeader) + "mac " +
         ToHex(ManifestMac(secret, body)) + '\n' + body;
}
size_t ManifestRetention(size_t cgus) {
  constexpr size_t kFloor = 4096, kCeiling = kManifestRetentionCeiling;
  return std::min(kCeiling,
                  std::max(kFloor, cgus > kCeiling ? kCeiling : 4 * cgus));
}
Manifest NextManifest(const std::vector<ManifestEntry>& current,
                      const Digest& executable, const Manifest* previous) {
  Manifest next;
  next.executable = executable;
  // Keys are distinct per CGU (the unit path is keyed); a repeat would make the
  // manifest unreadable (parse_manifest refuses duplicates), so only the first
  // is kept.
  const size_t retention = ManifestRetention(current.size());
  next.cgus.reserve(std::min(
      retention, current.size() + (previous ? previous->cgus.size() : 0)));
  std::unordered_set<Digest, DigestHash> kept;
  kept.reserve(next.cgus.capacity() + 1);
  for (const auto& entry : current) {
    if (kept.insert(entry.key).second) {
      next.cgus.push_back(entry);
    }
  }
  if (previous) {
    const size_t retained_cap = ManifestRetention(next.cgus.size());
    for (const auto& entry : previous->cgus) {
      if (next.cgus.size() >= retained_cap) {
        break;
      }
      if (kept.insert(entry.key).second) {
        next.cgus.push_back(entry);
      }
    }
  }
  return next;
}
std::optional<Manifest> ParseManifest(const Digest& secret,
                                      std::string_view bytes,
                                      size_t max_entries) {
  max_entries = std::min(max_entries, kManifestEntryLimit);
  if (bytes.size() > ManifestSizeBound(max_entries) ||
      !bytes.starts_with(kManifestHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kManifestHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, ManifestMac(secret, bytes))) {
    return std::nullopt;
  }
  Manifest manifest;
  const size_t est = std::min(max_entries, bytes.size() / 138 + 1);
  manifest.cgus.reserve(est);
  std::unordered_set<Digest, DigestHash> seen;
  seen.reserve(est);
  while (true) {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
      return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    if (line.starts_with("exe ")) {
      const auto executable = ParseHex(line.substr(4));
      if (!executable || !bytes.empty()) {
        return std::nullopt;
      }
      manifest.executable = *executable;
      return manifest;
    }
    // "cgu " + key + ' ' + digest + ' ' + size
    constexpr size_t kFixed = 4 + kHexSize + 1 + kHexSize + 1;
    if (!line.starts_with("cgu ") || line.size() <= kFixed ||
        line[4 + kHexSize] != ' ' || line[kFixed - 1] != ' ' ||
        manifest.cgus.size() >= max_entries) {
      return std::nullopt;
    }
    const auto key = ParseHex(line.substr(4, kHexSize));
    const auto digest = ParseHex(line.substr(4 + kHexSize + 1, kHexSize));
    const auto size = ParseSize(line.substr(kFixed));
    if (!key || !digest || !size || !seen.insert(*key).second) {
      return std::nullopt;
    }
    manifest.cgus.push_back({*key, *digest, *size});
  }
}
std::optional<Manifest> ReadManifest(const Digest& secret, const fs::path& file,
                                     size_t max_entries) {
  max_entries = std::min(max_entries, kManifestEntryLimit);
  try {
    const auto read = ReadBounded(file, ManifestSizeBound(max_entries));
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return ParseManifest(secret, read.text, max_entries);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

namespace {
constexpr std::string_view kCopiesHeader = "crux-cgu-copies 1\n";
Digest CopiesMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update("crux-cgu-copies-mac-1\n").Update(body);
  return hasher.GetDigest();
}
// "base " + hex + ' ' + count + '\n', then "fn " + name + '\n' per callee.
size_t CopyRecordSize(const CopyRecord& record) {
  size_t size =
      5 + kHexSize + 1 + std::to_string(record.callees.size()).size() + 1;
  for (const auto& name : record.callees) {
    size += 3 + name.size() + 1;
  }
  return size;
}
// A record format_copies can write and parse_copies reads back: names strictly
// ascending, non-empty, no '\n'.
bool WellFormed(const CopyRecord& record) {
  for (size_t i = 0; i < record.callees.size(); ++i) {
    const auto& name = record.callees[i];
    if (name.empty() || name.find('\n') != std::string::npos ||
        (i > 0 && !(record.callees[i - 1] < name))) {
      return false;
    }
  }
  return true;
}
}  // namespace
size_t CopiesSizeBound(size_t cgus) {
  constexpr size_t kFloor = size_t{16} << 20, kPerCgu = size_t{64} << 10;
  const size_t limit = std::numeric_limits<size_t>::max() / kPerCgu;
  return std::max(kFloor, (cgus > limit ? limit : cgus) * kPerCgu);
}
std::string FormatCopies(const Digest& secret,
                         const std::vector<CopyRecord>& records) {
  std::string body;
  for (const auto& record : records) {
    body += "base " + ToHex(record.base) + ' ' +
            std::to_string(record.callees.size()) + '\n';
    for (const auto& name : record.callees) {
      body += "fn ";
      body += name;
      body += '\n';
    }
  }
  return std::string(kCopiesHeader) + "mac " + ToHex(CopiesMac(secret, body)) +
         '\n' + body;
}
std::optional<std::vector<CopyRecord>> NextCopies(
    const std::vector<CopyRecord>& current,
    const std::vector<CopyRecord>* previous, size_t cgus) {
  const size_t bound = CopiesSizeBound(cgus);
  size_t size = kCopiesHeader.size() + 4 + kHexSize + 1;
  std::vector<CopyRecord> next;
  std::set<Digest> kept;
  for (const auto& record : current) {
    // A repeated base (never: the unit path is keyed) or a name the grammar
    // cannot hold would make the file unreadable, so neither is written.
    if (!WellFormed(record) || !kept.insert(record.base).second) {
      continue;
    }
    size += CopyRecordSize(record);
    next.push_back(record);
  }
  if (size > bound) {
    return std::nullopt;
  }
  if (previous) {
    const size_t retention = ManifestRetention(cgus);
    for (const auto& record : *previous) {
      if (next.size() >= retention) {
        break;
      }
      const size_t more = CopyRecordSize(record);
      if (size + more > bound) {
        break;
      }
      if (WellFormed(record) && kept.insert(record.base).second) {
        size += more;
        next.push_back(record);
      }
    }
  }
  return next;
}
std::optional<std::vector<CopyRecord>> ParseCopies(const Digest& secret,
                                                   std::string_view bytes,
                                                   size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(kCopiesHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kCopiesHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, CopiesMac(secret, bytes))) {
    return std::nullopt;
  }
  std::vector<CopyRecord> records;
  std::set<Digest> seen;
  const auto next_line = [&]() -> std::optional<std::string_view> {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
      return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return line;
  };
  while (!bytes.empty()) {
    // "base " + key + ' ' + count
    const auto line = next_line();
    constexpr size_t kFixed = 5 + kHexSize + 1;
    if (!line || !line->starts_with("base ") || line->size() <= kFixed ||
        (*line)[kFixed - 1] != ' ') {
      return std::nullopt;
    }
    const auto base = ParseHex(line->substr(5, kHexSize));
    // A count is bounded by the bytes left (each name line takes >= 5), so a
    // forged count never reserves or loops past the file.
    const auto count = ParseSize(line->substr(kFixed));
    if (!base || !count || *count > bytes.size() / 5 ||
        !seen.insert(*base).second) {
      return std::nullopt;
    }
    CopyRecord record{*base, {}};
    record.callees.reserve(static_cast<size_t>(*count));
    for (uint64_t i = 0; i < *count; ++i) {
      const auto name = next_line();
      if (!name || !name->starts_with("fn ") || name->size() == 3) {
        return std::nullopt;
      }
      const auto text = name->substr(3);
      if (!record.callees.empty() && !(record.callees.back() < text)) {
        return std::nullopt;
      }
      record.callees.emplace_back(text);
    }
    records.push_back(std::move(record));
  }
  return records;
}
std::optional<std::vector<CopyRecord>> ReadCopies(const Digest& secret,
                                                  const fs::path& file,
                                                  size_t max_bytes) {
  try {
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return ParseCopies(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
