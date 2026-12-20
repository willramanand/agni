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
#include "cache/files.h"
#include "cache/record_fields.h"
#include "hash.hpp"
#include "model/surface_hash.h"
#include "platform/files.h"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::AtomicWriteFile;
using cache_internal::HashField;
using cache_internal::ParseHex;

namespace {
constexpr std::string_view surface_deps_header = "crux-surface-deps 1\n";
constexpr std::string_view surface_deps_mac_domain =
    "crux-surface-deps-mac-1\n";

std::optional<size_t> parse_strict_decimal(std::string_view sv, size_t min_val,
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

size_t surface_dep_size_bound(size_t entries) {
  const uint64_t scaled = 256 + static_cast<uint64_t>(entries) * 340;
  return static_cast<size_t>(std::min<uint64_t>(scaled, surface_dep_max_bytes));
}

uint8_t split_surface_changed_mask(const SplitSurfaceHash& prev,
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

bool surface_dependency_matches(const SurfaceDependency& recorded,
                                const SplitSurfaceHash& upstream,
                                bool current_replace_bit) {
  if (!valid_surface_mask(recorded.consumed_mask) ||
      recorded.replace_bit != current_replace_bit) {
    return false;
  }
  return (split_surface_changed_mask(recorded.surface, upstream) &
          recorded.consumed_mask) == 0;
}

Digest consumed_surface_digest(const Digest& secret, const Digest& unit_key,
                               uint8_t consumed_mask, bool replace_bit,
                               const SplitSurfaceHash& upstream) {
  Hasher hasher(secret);
  hasher.update("crux-consumed-surface-1\n");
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
  return hasher.digest();
}

Digest combine_consumed_surface_key(
    const Digest& secret, const std::vector<SurfaceDependency>& deps) {
  std::vector<SurfaceDependency> sorted = deps;
  std::sort(sorted.begin(), sorted.end(),
            [](const SurfaceDependency& a, const SurfaceDependency& b) {
              return std::lexicographical_compare(
                  a.unit_key.begin(), a.unit_key.end(), b.unit_key.begin(),
                  b.unit_key.end());
            });
  Hasher hasher(secret);
  hasher.update("crux-importer-surface-key-1\n");
  HashField(hasher, std::to_string(sorted.size()));
  for (const auto& dep : sorted) {
    HashField(hasher,
              consumed_surface_digest(secret, dep.unit_key, dep.consumed_mask,
                                      dep.replace_bit, dep.surface));
  }
  return hasher.digest();
}

std::optional<std::string> format_surface_deps(
    const Digest& secret, const SurfaceDepManifest& manifest) {
  if (manifest.deps.size() > surface_dep_entry_limit) {
    return std::nullopt;
  }
  std::unordered_set<std::string> seen;
  seen.reserve(manifest.deps.size());
  std::string body;
  body.reserve(128 + manifest.deps.size() * 340);
  body += "slot " + to_hex(manifest.slot_key) + '\n';
  body += "deps " + std::to_string(manifest.deps.size()) + '\n';
  for (const auto& dep : manifest.deps) {
    if (!valid_surface_mask(dep.consumed_mask) ||
        !seen.emplace(reinterpret_cast<const char*>(dep.unit_key.data()),
                      dep.unit_key.size())
             .second) {
      return std::nullopt;
    }
    body += "sdep " + to_hex(dep.unit_key) + ' ' +
            std::to_string(static_cast<unsigned>(dep.consumed_mask)) + ' ' +
            (dep.replace_bit ? '1' : '0') + ' ' + to_hex(dep.surface.decl) +
            ' ' + to_hex(dep.surface.layout) + ' ' +
            to_hex(dep.surface.borrow_export) + ' ' +
            to_hex(dep.surface.inline_body) + '\n';
  }
  if (surface_deps_header.size() + 69 + body.size() > surface_dep_max_bytes) {
    return std::nullopt;
  }
  Hasher mac_hasher(secret);
  mac_hasher.update(surface_deps_mac_domain).update(body);
  return std::string(surface_deps_header) + "mac " +
         to_hex(mac_hasher.digest()) + '\n' + body;
}

std::optional<SurfaceDepManifest> parse_surface_deps(const Digest& secret,
                                                     std::string_view bytes,
                                                     size_t max_bytes) {
  if (bytes.size() > max_bytes || bytes.size() > surface_dep_max_bytes ||
      !bytes.starts_with(surface_deps_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(surface_deps_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + 64 + 1 || !bytes.starts_with(mac_tag) ||
      bytes[mac_tag.size() + 64] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(mac_tag.size(), 64));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + 64 + 1);
  Hasher mac_hasher(secret);
  mac_hasher.update(surface_deps_mac_domain).update(bytes);
  if (!DigestEqual(*recorded, mac_hasher.digest())) {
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
  const auto count = parse_strict_decimal(line, 0, surface_dep_entry_limit);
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
    const auto mask = parse_strict_decimal(
        *mask_tok, 1, surface_facet_mask(SurfaceFacet::All));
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

std::optional<SurfaceDepManifest> read_surface_deps(const Digest& secret,
                                                    const fs::path& file,
                                                    size_t max_bytes) {
  max_bytes = std::min(max_bytes, surface_dep_max_bytes);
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
    return parse_surface_deps(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool write_surface_deps(const Digest& secret, const fs::path& dir,
                        const SurfaceDepManifest& manifest) {
  try {
    const auto formatted = format_surface_deps(secret, manifest);
    if (!formatted) {
      return false;
    }
    return AtomicWriteFile(dir, to_hex(manifest.slot_key) + ".sdep",
                           "surface dependency", *formatted);
  } catch (const std::exception&) {
    return false;
  }
}

Digest package_surface_context_digest(
    const Digest& secret, std::string_view summary_context,
    std::string_view package_id, const fs::path& package_root,
    const std::vector<PackageSnapshotDep>& upstream_deps) {
  std::vector<PackageSnapshotDep> sorted = upstream_deps;
  std::sort(sorted.begin(), sorted.end(),
            [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
              return a.package_id < b.package_id;
            });
  Hasher hasher(secret);
  hasher.update("crux-pkg-snapshot-ctx-1\n");
  HashField(hasher, summary_context);
  HashField(hasher, package_id);
  HashField(hasher, package_root.generic_string());
  HashField(hasher, std::to_string(sorted.size()));
  for (const auto& dep : sorted) {
    HashField(hasher, dep.package_id);
    HashField(hasher, consumed_surface_digest(secret, dep.surface_key,
                                              dep.consumed_mask,
                                              dep.replace_bit, dep.surface));
  }
  return hasher.digest();
}

bool package_snapshot_deps_match(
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
    if (!surface_dependency_matches(rec, it->second.first, it->second.second)) {
      return false;
    }
  }
  return true;
}

}  // namespace crux
