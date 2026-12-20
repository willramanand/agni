#include "cache/surface_dependencies.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/hash.h"
#include "cache/files.h"
#include "cache/record_fields.h"
#include "model/surface_hash.h"
#include "platform/files.h"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::AtomicWriteFile;
using cache_internal::HashField;
using cache_internal::ParseHex;

namespace {
constexpr std::string_view kSurfaceDepsHeader = "crux-surface-deps 1\n";
constexpr std::string_view kSurfaceDepsMacDomain = "crux-surface-deps-mac-1\n";

std::optional<size_t> ParseStrictDecimal(std::string_view sv, size_t min_val,
                                         size_t max_val) {
  if (sv.empty() || sv.size() > 20 || (sv.size() > 1 && sv.front() == '0')) {
    return std::nullopt;
  }
  size_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(sv.data(), sv.data() + sv.size(), value);
  if (ec != std::errc{} || ptr != sv.data() + sv.size() || value < min_val ||
      value > max_val) {
    return std::nullopt;
  }
  return value;
}
}  // namespace

size_t SurfaceDepSizeBound(size_t entries) {
  const uint64_t scaled = 256 + static_cast<uint64_t>(entries) * 340;
  return static_cast<size_t>(std::min<uint64_t>(scaled, kSurfaceDepMaxBytes));
}

uint8_t SplitSurfaceChangedMask(const SplitSurfaceHash& prev,
                                const SplitSurfaceHash& next) {
  uint8_t changed = 0;
  if (!DigestEqual(prev.decl, next.decl)) {
    changed |= surface_facet_mask(SurfaceFacet::Decl);
  }
  if (!DigestEqual(prev.layout, next.layout)) {
    changed |= surface_facet_mask(SurfaceFacet::Layout);
  }
  if (!DigestEqual(prev.borrow_export, next.borrow_export)) {
    changed |= surface_facet_mask(SurfaceFacet::BorrowExport);
  }
  if (!DigestEqual(prev.inline_body, next.inline_body)) {
    changed |= surface_facet_mask(SurfaceFacet::Inline);
  }
  return changed;
}

bool SurfaceDependencyMatches(const SurfaceDependency& recorded,
                              const SplitSurfaceHash& upstream,
                              bool current_replace_bit) {
  if (!valid_surface_mask(recorded.consumed_mask) ||
      recorded.replace_bit != current_replace_bit) {
    return false;
  }
  return (SplitSurfaceChangedMask(recorded.surface, upstream) &
          recorded.consumed_mask) == 0;
}

Digest ConsumedSurfaceDigest(const Digest& secret, const Digest& unit_key,
                             uint8_t consumed_mask, bool replace_bit,
                             const SplitSurfaceHash& upstream) {
  Hasher hasher(secret);
  hasher.Update("crux-consumed-surface-1\n");
  HashField(hasher, unit_key);
  HashField(hasher, std::to_string(consumed_mask));
  HashField(hasher, replace_bit ? "1" : "0");
  if ((consumed_mask & surface_facet_mask(SurfaceFacet::Decl)) != 0) {
    HashField(hasher, "decl");
    HashField(hasher, upstream.decl);
  }
  if ((consumed_mask & surface_facet_mask(SurfaceFacet::Layout)) != 0) {
    HashField(hasher, "layout");
    HashField(hasher, upstream.layout);
  }
  if ((consumed_mask & surface_facet_mask(SurfaceFacet::BorrowExport)) != 0) {
    HashField(hasher, "borrow");
    HashField(hasher, upstream.borrow_export);
  }
  if ((consumed_mask & surface_facet_mask(SurfaceFacet::Inline)) != 0) {
    HashField(hasher, "inline");
    HashField(hasher, upstream.inline_body);
  }
  return hasher.GetDigest();
}

Digest CombineConsumedSurfaceKey(const Digest& secret,
                                 const std::vector<SurfaceDependency>& deps) {
  std::vector<SurfaceDependency> sorted = deps;
  std::sort(sorted.begin(), sorted.end(),
            [](const SurfaceDependency& a, const SurfaceDependency& b) {
              return std::lexicographical_compare(
                  a.unit_key.begin(), a.unit_key.end(), b.unit_key.begin(),
                  b.unit_key.end());
            });
  Hasher hasher(secret);
  hasher.Update("crux-importer-surface-key-1\n");
  HashField(hasher, std::to_string(sorted.size()));
  for (const auto& dep : sorted) {
    HashField(hasher,
              ConsumedSurfaceDigest(secret, dep.unit_key, dep.consumed_mask,
                                    dep.replace_bit, dep.surface));
  }
  return hasher.GetDigest();
}

std::optional<std::string> FormatSurfaceDeps(
    const Digest& secret, const SurfaceDepManifest& manifest) {
  if (manifest.deps.size() > kSurfaceDepEntryLimit) {
    return std::nullopt;
  }
  std::unordered_set<std::string> seen;
  seen.reserve(manifest.deps.size());
  std::string body;
  body.reserve(128 + manifest.deps.size() * 340);
  body += "slot " + ToHex(manifest.slot_key) + '\n';
  body += "deps " + std::to_string(manifest.deps.size()) + '\n';
  for (const auto& dep : manifest.deps) {
    if (!valid_surface_mask(dep.consumed_mask) ||
        !seen.emplace(reinterpret_cast<const char*>(dep.unit_key.data()),
                      dep.unit_key.size())
             .second) {
      return std::nullopt;
    }
    body += "sdep " + ToHex(dep.unit_key) + ' ' +
            std::to_string(static_cast<unsigned>(dep.consumed_mask)) + ' ' +
            (dep.replace_bit ? '1' : '0') + ' ' + ToHex(dep.surface.decl) +
            ' ' + ToHex(dep.surface.layout) + ' ' +
            ToHex(dep.surface.borrow_export) + ' ' +
            ToHex(dep.surface.inline_body) + '\n';
  }
  if (kSurfaceDepsHeader.size() + 69 + body.size() > kSurfaceDepMaxBytes) {
    return std::nullopt;
  }
  Hasher mac_hasher(secret);
  mac_hasher.Update(kSurfaceDepsMacDomain).Update(body);
  return std::string(kSurfaceDepsHeader) + "mac " +
         ToHex(mac_hasher.GetDigest()) + '\n' + body;
}

std::optional<SurfaceDepManifest> ParseSurfaceDeps(const Digest& secret,
                                                   std::string_view bytes,
                                                   size_t max_bytes) {
  if (bytes.size() > max_bytes || bytes.size() > kSurfaceDepMaxBytes ||
      !bytes.starts_with(kSurfaceDepsHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kSurfaceDepsHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + 64 + 1 || !bytes.starts_with(kMacTag) ||
      bytes[kMacTag.size() + 64] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), 64));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + 64 + 1);
  Hasher mac_hasher(secret);
  mac_hasher.Update(kSurfaceDepsMacDomain).Update(bytes);
  if (!DigestEqual(*recorded, mac_hasher.GetDigest())) {
    return std::nullopt;
  }

  auto next_line = [&](std::string_view& line) -> bool {
    const size_t nl = bytes.find('\n');
    if (nl == std::string_view::npos) {
      return false;
    }
    line = bytes.substr(0, nl);
    bytes.remove_prefix(nl + 1);
    return true;
  };
  auto take_tok = [](std::string_view& cur) -> std::optional<std::string_view> {
    if (cur.empty()) {
      return std::nullopt;
    }
    const size_t sp = cur.find(' ');
    if (sp == std::string_view::npos) {
      auto out = cur;
      cur = {};
      return out;
    }
    auto out = cur.substr(0, sp);
    cur.remove_prefix(sp + 1);
    return out;
  };
  auto take_digest = [&](std::string_view& cur) -> std::optional<Digest> {
    const auto tok = take_tok(cur);
    return tok ? ParseHex(*tok) : std::nullopt;
  };

  SurfaceDepManifest out;
  std::string_view line;
  if (!next_line(line) || !line.starts_with("slot ")) {
    return std::nullopt;
  }
  line.remove_prefix(5);
  const auto slot = ParseHex(line);
  if (!slot) {
    return std::nullopt;
  }
  out.slot_key = *slot;

  if (!next_line(line) || !line.starts_with("deps ")) {
    return std::nullopt;
  }
  line.remove_prefix(5);
  const auto count = ParseStrictDecimal(line, 0, kSurfaceDepEntryLimit);
  if (!count || *count > bytes.size() / 320) {
    return std::nullopt;
  }
  out.deps.reserve(*count);

  std::unordered_set<std::string> seen;
  seen.reserve(*count);
  for (size_t i = 0; i < *count; ++i) {
    if (!next_line(line) || !line.starts_with("sdep ")) {
      return std::nullopt;
    }
    line.remove_prefix(5);
    const auto unit_key = take_digest(line);
    const auto mask_tok = take_tok(line);
    const auto rep_tok = take_tok(line);
    const auto decl = take_digest(line);
    const auto layout = take_digest(line);
    const auto borrow_export = take_digest(line);
    const auto inline_body = take_digest(line);
    if (!unit_key || !mask_tok || !rep_tok || !decl || !layout ||
        !borrow_export || !inline_body || !line.empty()) {
      return std::nullopt;
    }
    const auto mask =
        ParseStrictDecimal(*mask_tok, 1, surface_facet_mask(SurfaceFacet::All));
    if (!mask || !valid_surface_mask(static_cast<uint8_t>(*mask)) ||
        (*rep_tok != "0" && *rep_tok != "1")) {
      return std::nullopt;
    }
    if (!seen.emplace(reinterpret_cast<const char*>(unit_key->data()),
                      unit_key->size())
             .second) {
      return std::nullopt;
    }
    SurfaceDependency dep;
    dep.unit_key = *unit_key;
    dep.consumed_mask = static_cast<uint8_t>(*mask);
    dep.replace_bit = (*rep_tok == "1");
    dep.surface = {*decl, *layout, *borrow_export, *inline_body};
    out.deps.push_back(dep);
  }
  if (!bytes.empty()) {
    return std::nullopt;
  }
  return out;
}

std::optional<SurfaceDepManifest> ReadSurfaceDeps(const Digest& secret,
                                                  const fs::path& file,
                                                  size_t max_bytes) {
  max_bytes = std::min(max_bytes, kSurfaceDepMaxBytes);
  try {
    if (file.empty()) {
      return std::nullopt;
    }
    const fs::path parent = file.parent_path();
    if (!parent.empty()) {
      RequireNoLinks(parent, file.filename(), "surface dependency file");
    }
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return ParseSurfaceDeps(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool WriteSurfaceDeps(const Digest& secret, const fs::path& dir,
                      const SurfaceDepManifest& manifest) {
  try {
    const auto formatted = FormatSurfaceDeps(secret, manifest);
    if (!formatted) {
      return false;
    }
    return AtomicWriteFile(dir, ToHex(manifest.slot_key) + ".sdep",
                           "surface dependency", *formatted);
  } catch (const std::exception&) {
    return false;
  }
}

Digest PackageSurfaceContextDigest(
    const Digest& secret, std::string_view summary_context,
    std::string_view package_id, const fs::path& package_root,
    const std::vector<PackageSnapshotDep>& upstream_deps) {
  std::vector<PackageSnapshotDep> sorted = upstream_deps;
  std::sort(sorted.begin(), sorted.end(),
            [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
              return a.package_id < b.package_id;
            });
  Hasher hasher(secret);
  hasher.Update("crux-pkg-snapshot-ctx-1\n");
  HashField(hasher, summary_context);
  HashField(hasher, package_id);
  HashField(hasher, package_root.generic_string());
  HashField(hasher, std::to_string(sorted.size()));
  for (const auto& dep : sorted) {
    HashField(hasher, dep.package_id);
    HashField(hasher,
              ConsumedSurfaceDigest(secret, dep.surface_key, dep.consumed_mask,
                                    dep.replace_bit, dep.surface));
  }
  return hasher.GetDigest();
}

bool PackageSnapshotDepsMatch(
    const std::vector<PackageSnapshotDep>& recorded,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states) {
  for (const auto& dep : recorded) {
    const auto it = upstream_states.find(dep.package_id);
    if (it == upstream_states.end()) {
      return false;
    }
    const SurfaceDependency rec{dep.surface_key, dep.consumed_mask,
                                dep.replace_bit, dep.surface};
    if (!SurfaceDependencyMatches(rec, it->second.first, it->second.second)) {
      return false;
    }
  }
  return true;
}

}  // namespace crux
