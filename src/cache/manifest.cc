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
#include "cache/record_fields.h"
#include "hash.hpp"
#include "platform/files.h"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::hex_size;
using cache_internal::parse_hex;
using cache_internal::parse_size;

namespace {

constexpr std::string_view manifest_header = "crux-cgu-manifest 4\n";
constexpr std::string_view manifest_mac_domain = "crux-cgu-manifest-mac-1\n";
Digest manifest_mac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.update(manifest_mac_domain).update(body);
  return hasher.digest();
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

std::optional<std::string> format_manifest(const Digest& secret,
                                           const Manifest& manifest) {
  if (manifest.cgus.size() > manifest_entry_limit) {
    return std::nullopt;
  }
  std::string body;
  body.reserve(manifest.cgus.size() * (4 + 2 * hex_size + 16) + 4 + hex_size +
               1);
  for (const auto& entry : manifest.cgus) {
    body += "cgu " + to_hex(entry.key) + ' ' + to_hex(entry.digest) + ' ' +
            std::to_string(entry.size) + '\n';
  }
  body += "exe " + to_hex(manifest.executable) + '\n';
  return std::string(manifest_header) + "mac " +
         to_hex(manifest_mac(secret, body)) + '\n' + body;
}
size_t manifest_retention(size_t cgus) {
  constexpr size_t floor = 4096, ceiling = manifest_retention_ceiling;
  return std::min(ceiling,
                  std::max(floor, cgus > ceiling ? ceiling : 4 * cgus));
}
Manifest next_manifest(const std::vector<ManifestEntry>& current,
                       const Digest& executable, const Manifest* previous) {
  Manifest next;
  next.executable = executable;
  // Keys are distinct per CGU (the unit path is keyed); a repeat would make the
  // manifest unreadable (parse_manifest refuses duplicates), so only the first
  // is kept.
  const size_t retention = manifest_retention(current.size());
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
    const size_t retained_cap = manifest_retention(next.cgus.size());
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
std::optional<Manifest> parse_manifest(const Digest& secret,
                                       std::string_view bytes,
                                       size_t max_entries) {
  max_entries = std::min(max_entries, manifest_entry_limit);
  if (bytes.size() > manifest_size_bound(max_entries) ||
      !bytes.starts_with(manifest_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(manifest_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, manifest_mac(secret, bytes))) {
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
      const auto executable = parse_hex(line.substr(4));
      if (!executable || !bytes.empty()) {
        return std::nullopt;
      }
      manifest.executable = *executable;
      return manifest;
    }
    // "cgu " + key + ' ' + digest + ' ' + size
    constexpr size_t fixed = 4 + hex_size + 1 + hex_size + 1;
    if (!line.starts_with("cgu ") || line.size() <= fixed ||
        line[4 + hex_size] != ' ' || line[fixed - 1] != ' ' ||
        manifest.cgus.size() >= max_entries) {
      return std::nullopt;
    }
    const auto key = parse_hex(line.substr(4, hex_size));
    const auto digest = parse_hex(line.substr(4 + hex_size + 1, hex_size));
    const auto size = parse_size(line.substr(fixed));
    if (!key || !digest || !size || !seen.insert(*key).second) {
      return std::nullopt;
    }
    manifest.cgus.push_back({*key, *digest, *size});
  }
}
std::optional<Manifest> read_manifest(const Digest& secret,
                                      const fs::path& file,
                                      size_t max_entries) {
  max_entries = std::min(max_entries, manifest_entry_limit);
  try {
    const auto read = ReadBounded(file, manifest_size_bound(max_entries));
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return parse_manifest(secret, read.text, max_entries);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

namespace {
constexpr std::string_view copies_header = "crux-cgu-copies 1\n";
Digest copies_mac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.update("crux-cgu-copies-mac-1\n").update(body);
  return hasher.digest();
}
// "base " + hex + ' ' + count + '\n', then "fn " + name + '\n' per callee.
size_t copy_record_size(const CopyRecord& record) {
  size_t size =
      5 + hex_size + 1 + std::to_string(record.callees.size()).size() + 1;
  for (const auto& name : record.callees) {
    size += 3 + name.size() + 1;
  }
  return size;
}
// A record format_copies can write and parse_copies reads back: names strictly
// ascending, non-empty, no '\n'.
bool well_formed(const CopyRecord& record) {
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
size_t copies_size_bound(size_t cgus) {
  constexpr size_t floor = size_t{16} << 20, per_cgu = size_t{64} << 10;
  const size_t limit = std::numeric_limits<size_t>::max() / per_cgu;
  return std::max(floor, (cgus > limit ? limit : cgus) * per_cgu);
}
std::string format_copies(const Digest& secret,
                          const std::vector<CopyRecord>& records) {
  std::string body;
  for (const auto& record : records) {
    body += "base " + to_hex(record.base) + ' ' +
            std::to_string(record.callees.size()) + '\n';
    for (const auto& name : record.callees) {
      body += "fn ";
      body += name;
      body += '\n';
    }
  }
  return std::string(copies_header) + "mac " +
         to_hex(copies_mac(secret, body)) + '\n' + body;
}
std::optional<std::vector<CopyRecord>> next_copies(
    const std::vector<CopyRecord>& current,
    const std::vector<CopyRecord>* previous, size_t cgus) {
  const size_t bound = copies_size_bound(cgus);
  size_t size = copies_header.size() + 4 + hex_size + 1;
  std::vector<CopyRecord> next;
  std::set<Digest> kept;
  for (const auto& record : current) {
    // A repeated base (never: the unit path is keyed) or a name the grammar
    // cannot hold would make the file unreadable, so neither is written.
    if (!well_formed(record) || !kept.insert(record.base).second) {
      continue;
    }
    size += copy_record_size(record);
    next.push_back(record);
  }
  if (size > bound) {
    return std::nullopt;
  }
  if (previous) {
    const size_t retention = manifest_retention(cgus);
    for (const auto& record : *previous) {
      if (next.size() >= retention) {
        break;
      }
      const size_t more = copy_record_size(record);
      if (size + more > bound) {
        break;
      }
      if (well_formed(record) && kept.insert(record.base).second) {
        size += more;
        next.push_back(record);
      }
    }
  }
  return next;
}
std::optional<std::vector<CopyRecord>> parse_copies(const Digest& secret,
                                                    std::string_view bytes,
                                                    size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(copies_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(copies_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, copies_mac(secret, bytes))) {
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
    constexpr size_t fixed = 5 + hex_size + 1;
    if (!line || !line->starts_with("base ") || line->size() <= fixed ||
        (*line)[fixed - 1] != ' ') {
      return std::nullopt;
    }
    const auto base = parse_hex(line->substr(5, hex_size));
    // A count is bounded by the bytes left (each name line takes >= 5), so a
    // forged count never reserves or loops past the file.
    const auto count = parse_size(line->substr(fixed));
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
std::optional<std::vector<CopyRecord>> read_copies(const Digest& secret,
                                                   const fs::path& file,
                                                   size_t max_bytes) {
  try {
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return parse_copies(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
