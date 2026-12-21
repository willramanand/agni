#include "cache/SurfaceDependencies.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/RecordFields.hpp"
#include "model/SurfaceHash.hpp"
#include "platform/Files.hpp"

namespace Agni {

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
  if (!DigestEqual(prev.m_Decl, next.m_Decl)) {
    changed |= SurfaceFacetMask(SurfaceFacet::Decl);
  }
  if (!DigestEqual(prev.m_Layout, next.m_Layout)) {
    changed |= SurfaceFacetMask(SurfaceFacet::Layout);
  }
  if (!DigestEqual(prev.m_BorrowExport, next.m_BorrowExport)) {
    changed |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
  }
  if (!DigestEqual(prev.m_InlineBody, next.m_InlineBody)) {
    changed |= SurfaceFacetMask(SurfaceFacet::Inline);
  }
  return changed;
}

bool SurfaceDependencyMatches(const SurfaceDependency& recorded,
                              const SplitSurfaceHash& upstream,
                              bool current_replace_bit) {
  if (!ValidSurfaceMask(recorded.m_ConsumedMask) ||
      recorded.m_ReplaceBit != current_replace_bit) {
    return false;
  }
  return (SplitSurfaceChangedMask(recorded.m_Surface, upstream) &
          recorded.m_ConsumedMask) == 0;
}

Digest ConsumedSurfaceDigest(const Digest& secret, const Digest& unit_key,
                             uint8_t consumed_mask, bool replace_bit,
                             const SplitSurfaceHash& upstream) {
  Hasher hasher(secret);
  hasher.Update("crux-consumed-surface-1\n");
  HashField(hasher, unit_key);
  HashField(hasher, std::to_string(consumed_mask));
  HashField(hasher, replace_bit ? "1" : "0");
  if ((consumed_mask & SurfaceFacetMask(SurfaceFacet::Decl)) != 0) {
    HashField(hasher, "decl");
    HashField(hasher, upstream.m_Decl);
  }
  if ((consumed_mask & SurfaceFacetMask(SurfaceFacet::Layout)) != 0) {
    HashField(hasher, "layout");
    HashField(hasher, upstream.m_Layout);
  }
  if ((consumed_mask & SurfaceFacetMask(SurfaceFacet::BorrowExport)) != 0) {
    HashField(hasher, "borrow");
    HashField(hasher, upstream.m_BorrowExport);
  }
  if ((consumed_mask & SurfaceFacetMask(SurfaceFacet::Inline)) != 0) {
    HashField(hasher, "inline");
    HashField(hasher, upstream.m_InlineBody);
  }
  return hasher.GetDigest();
}

Digest CombineConsumedSurfaceKey(const Digest& secret,
                                 const std::vector<SurfaceDependency>& deps) {
  std::vector<SurfaceDependency> sorted = deps;
  std::sort(sorted.begin(), sorted.end(),
            [](const SurfaceDependency& a, const SurfaceDependency& b) {
              return std::lexicographical_compare(
                  a.m_UnitKey.begin(), a.m_UnitKey.end(), b.m_UnitKey.begin(),
                  b.m_UnitKey.end());
            });
  Hasher hasher(secret);
  hasher.Update("crux-importer-surface-key-1\n");
  HashField(hasher, std::to_string(sorted.size()));
  for (const auto& dep : sorted) {
    HashField(hasher,
              ConsumedSurfaceDigest(secret, dep.m_UnitKey, dep.m_ConsumedMask,
                                    dep.m_ReplaceBit, dep.m_Surface));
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
    if (!ValidSurfaceMask(dep.m_ConsumedMask) ||
        !seen.emplace(reinterpret_cast<const char*>(dep.m_UnitKey.data()),
                      dep.m_UnitKey.size())
             .second) {
      return std::nullopt;
    }
    body += "sdep " + ToHex(dep.m_UnitKey) + ' ' +
            std::to_string(static_cast<unsigned>(dep.m_ConsumedMask)) + ' ' +
            (dep.m_ReplaceBit ? '1' : '0') + ' ' + ToHex(dep.m_Surface.m_Decl) +
            ' ' + ToHex(dep.m_Surface.m_Layout) + ' ' +
            ToHex(dep.m_Surface.m_BorrowExport) + ' ' +
            ToHex(dep.m_Surface.m_InlineBody) + '\n';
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
        ParseStrictDecimal(*mask_tok, 1, SurfaceFacetMask(SurfaceFacet::All));
    if (!mask || !ValidSurfaceMask(static_cast<uint8_t>(*mask)) ||
        (*rep_tok != "0" && *rep_tok != "1")) {
      return std::nullopt;
    }
    if (!seen.emplace(reinterpret_cast<const char*>(unit_key->data()),
                      unit_key->size())
             .second) {
      return std::nullopt;
    }
    SurfaceDependency dep;
    dep.m_UnitKey = *unit_key;
    dep.m_ConsumedMask = static_cast<uint8_t>(*mask);
    dep.m_ReplaceBit = (*rep_tok == "1");
    dep.m_Surface = {*decl, *layout, *borrow_export, *inline_body};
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
  if (file.empty()) {
    return std::nullopt;
  }
  const fs::path parent = file.parent_path();
  if (!parent.empty()) {
    if (!TryRequireNoLinks(parent, file.filename(),
                           "surface dependency file")) {
      return std::nullopt;
    }
  }
  const auto read = ReadBounded(file, max_bytes);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  return ParseSurfaceDeps(secret, read.m_Text, max_bytes);
}

bool WriteSurfaceDeps(const Digest& secret, const fs::path& dir,
                      const SurfaceDepManifest& manifest) {
  const auto formatted = FormatSurfaceDeps(secret, manifest);
  if (!formatted) {
    return false;
  }
  return AtomicWriteFile(dir, ToHex(manifest.slot_key) + ".sdep",
                         "surface dependency", *formatted);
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

}  // namespace Agni
