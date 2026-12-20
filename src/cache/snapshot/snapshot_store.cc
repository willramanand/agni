#include "cache/snapshot/snapshot_store.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/string_hash.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/manifest.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/source_stamp.h"
#include "cache/stat_index.h"
#include "daemon.hpp"
#include "daemon/snapshot_cache.h"
#include "hash.hpp"
#include "language/capabilities.h"
#include "model/arena.h"
#include "model/module.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"

namespace crux {

namespace fs = std::filesystem;

using snapshot_internal::AstReader;
using snapshot_internal::BinReader;
using snapshot_internal::compute_manifest_digest;
using snapshot_internal::compute_snapshot_mac;
using snapshot_internal::decode_program_tables;
using snapshot_internal::ProgramTablesBlob;
using snapshot_internal::read_source_stamp;
using snapshot_internal::read_u32_le_raw;
using snapshot_internal::valid_export_token;

namespace {

constexpr std::string_view snapshot_ctx_domain = "crux-std-cxmod-ctx-1\n";
bool ascii_iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    const auto la = (ca >= 'A' && ca <= 'Z')
                        ? static_cast<unsigned char>(ca - 'A' + 'a')
                        : ca;
    const auto lb = (cb >= 'A' && cb <= 'Z')
                        ? static_cast<unsigned char>(cb - 'A' + 'a')
                        : cb;
    if (la != lb) {
      return false;
    }
  }
  return true;
}

std::string make_export_key(std::string_view from_module,
                            std::string_view symbol_name) {
  std::string key;
  key.reserve(from_module.size() + 1 + symbol_name.size());
  key.append(from_module);
  key.push_back('\x1f');
  key.append(symbol_name);
  return key;
}

}  // namespace

bool std_snapshot_enabled() {
  if (const auto val = AgniEnv("STD_SNAPSHOT")) {
    if (ascii_iequals(*val, "off") || *val == "0" ||
        ascii_iequals(*val, "false")) {
      return false;
    }
  }
  return true;
}

int64_t std_snapshot_now_ns() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

namespace {
bool snapshot_stat_is_clean(const FileStatMeta& st, int64_t now_ns) {
  if (st.file_id_lo == 0 && st.file_id_hi == 0) {
    return false;
  }
  const int64_t newest_ns = std::max(st.mtime_ns, st.ctime_ns);
  if (st.mtime_ns <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
    return false;
  }
  return (now_ns - newest_ns) >= stat_index_racily_clean_ns;
}
}  // namespace

Digest std_snapshot_context_digest(std::string_view std_summary_context,
                                   const fs::path& std_root) {
  Hasher h;
  h.update(snapshot_ctx_domain);
  h.update(std::to_string(std_snapshot_version)).update("\n");
  h.update(std::to_string(std_summary_context.size()))
      .update(":")
      .update(std_summary_context)
      .update("\n");
  const std::string root_str = std_root.generic_string();
  h.update(std::to_string(root_str.size()))
      .update(":")
      .update(root_str)
      .update("\n");
  if (kStrictCapabilityPromises) {
    h.update("strict_cap_promises=1\n");
  }
  return h.digest();
}

bool StdSnapshot::decode_unit(size_t snap_idx, const fs::path& canonical_path,
                              Source& out_source, Module& out_module,
                              std::vector<Span>& out_inactive_spans,
                              StdSnapshotUnitFixups& out_fixups) const {
  if (snap_idx >= units.size()) {
    return false;
  }
  const auto& u = units[snap_idx];
  const std::string_view raw = raw_view();
  if (static_cast<size_t>(u.source_offset) + u.source_size > raw.size() ||
      static_cast<size_t>(u.blob_offset) + u.blob_size > raw.size()) {
    return false;
  }
  out_source.path = canonical_path.string();
  out_source.text.assign(raw.data() + u.source_offset, u.source_size);
  out_source.index_lines();

  BinReader reader(raw.data() + u.blob_offset, u.blob_size);
  if (!reader.read_string_table()) {
    return false;
  }
  out_fixups = {};
  out_inactive_spans.clear();
  out_module = Module{};
  auto arena = ensure_arena(out_module);
  {
    AstArenaScope scope(arena.get());
    AstReader ar{reader, &out_fixups, nullptr, nullptr};
    ar.read_unit_blob(out_module, out_inactive_spans);
  }
  if (reader.failed || reader.remaining() != 0) {
    return false;
  }
  // Rebuild constant_index and alias_index for O(1) lookup by user units.
  out_module.constant_index = std::make_unique<StringUnorderedMap<size_t>>();
  out_module.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
  out_module.constant_index->reserve(out_module.constants.size());
  out_module.alias_index->reserve(out_module.aliases.size());
  for (size_t i = 0; i < out_module.constants.size(); ++i) {
    (*out_module.constant_index)[out_module.constants[i].name] = i;
  }
  for (size_t i = 0; i < out_module.aliases.size(); ++i) {
    (*out_module.alias_index)[out_module.aliases[i].name] = i;
  }
  return true;
}

std::optional<StdSnapshot> parse_std_snapshot(
    const Digest& secret, const Digest& expected_context_digest,
    std::string bytes, size_t max_bytes) {
  if (bytes.size() < std_snapshot_header_bytes || bytes.size() > max_bytes) {
    return std::nullopt;
  }
  if (std::memcmp(bytes.data(), std_snapshot_magic,
                  sizeof(std_snapshot_magic)) != 0) {
    return std::nullopt;
  }
  const uint32_t version = read_u32_le_raw(bytes.data() + 8);
  const uint32_t flags = read_u32_le_raw(bytes.data() + 12);
  if (version != std_snapshot_version || flags != 0) {
    return std::nullopt;
  }
  Digest recorded_mac{};
  std::memcpy(recorded_mac.data(), bytes.data() + 16, hash_size);
  const std::string_view header16(bytes.data(), 16);
  const std::string_view payload(bytes.data() + std_snapshot_header_bytes,
                                 bytes.size() - std_snapshot_header_bytes);
  // Authenticate entire header + payload in constant time BEFORE parsing any
  // payload byte!
  const Digest computed_mac = compute_snapshot_mac(secret, header16, payload);
  if (!DigestEqual(recorded_mac, computed_mac)) {
    return std::nullopt;
  }

  if (daemon_is_server_process()) {
    if (auto cached = DaemonLookupStdSnapshot(secret, expected_context_digest,
                                              computed_mac, bytes.size())) {
      return cached;
    }
  }

  BinReader r(payload.data(), payload.size());
  StdSnapshot snap;
  if (!r.read_bytes(snap.context_digest.data(), hash_size) ||
      !r.read_bytes(snap.manifest_digest.data(), hash_size)) {
    return std::nullopt;
  }
  if (!DigestEqual(snap.context_digest, expected_context_digest)) {
    return std::nullopt;
  }
  snap.prog_offset = r.u32();
  snap.prog_size = r.u32();
  const size_t unit_count = r.count(std_snapshot_max_units, 32);
  if (r.failed ||
      static_cast<uint64_t>(snap.prog_offset) + snap.prog_size > bytes.size() ||
      snap.prog_offset < std_snapshot_header_bytes) {
    return std::nullopt;
  }
  snap.units.resize(unit_count);
  snap.by_rel_path.reserve(unit_count);
  snap.by_module_name.reserve(unit_count);
  for (size_t i = 0; i < unit_count; ++i) {
    auto& u = snap.units[i];
    u.module_name = r.raw_str();
    if (!read_source_stamp(r, u)) {
      return std::nullopt;
    }
    const size_t dep_n = r.count(std_snapshot_max_units, 1);
    if (r.failed) {
      return std::nullopt;
    }
    u.dep_modules.resize(dep_n);
    for (size_t j = 0; j < dep_n; ++j) {
      u.dep_modules[j] = r.raw_str();
    }
    u.source_offset = r.u32();
    u.source_size = r.u32();
    u.blob_offset = r.u32();
    u.blob_size = r.u32();
    if (r.failed || u.module_name.empty() ||
        u.source_offset < std_snapshot_header_bytes ||
        u.blob_offset < std_snapshot_header_bytes ||
        static_cast<uint64_t>(u.source_offset) + u.source_size > bytes.size() ||
        static_cast<uint64_t>(u.blob_offset) + u.blob_size > bytes.size()) {
      return std::nullopt;
    }
    if (i > 0 && !(snap.units[i - 1].module_name < u.module_name)) {
      return std::nullopt;
    }
    if (!snap.by_rel_path.emplace(u.rel_path, i).second ||
        !snap.by_module_name.emplace(u.module_name, i).second) {
      return std::nullopt;
    }
  }
  const size_t route_count = r.count(std_snapshot_max_export_routes, 16);
  if (r.failed) {
    return std::nullopt;
  }
  snap.export_routes.resize(route_count);
  snap.by_export_key.reserve(route_count);
  for (size_t i = 0; i < route_count; ++i) {
    auto& route = snap.export_routes[i];
    route.from_module = r.raw_str();
    route.symbol_name = r.raw_str();
    route.target_module = r.raw_str();
    route.target_symbol = r.raw_str();
    if (r.failed || !valid_export_token(route.from_module) ||
        !valid_export_token(route.symbol_name) ||
        !valid_export_token(route.target_module) ||
        !valid_export_token(route.target_symbol) ||
        !snap.by_module_name.contains(route.target_module)) {
      return std::nullopt;
    }
    const size_t hop_n = r.count(std_snapshot_max_export_hops, 48);
    if (r.failed || hop_n == 0) {
      return std::nullopt;
    }
    route.hops.resize(hop_n);
    for (size_t j = 0; j < hop_n; ++j) {
      auto& hop = route.hops[j];
      hop.module_name = r.raw_str();
      if (!read_source_stamp(r, hop)) {
        return std::nullopt;
      }
      hop.source_size = r.u32();
      if (r.failed || !valid_export_token(hop.module_name)) {
        return std::nullopt;
      }
    }
    if (i > 0) {
      const auto& prev = snap.export_routes[i - 1];
      if (std::tie(prev.from_module, prev.symbol_name) >=
          std::tie(route.from_module, route.symbol_name)) {
        return std::nullopt;
      }
    }
    if (!snap.by_export_key
             .emplace(make_export_key(route.from_module, route.symbol_name), i)
             .second) {
      return std::nullopt;
    }
  }
  if (r.failed) {
    return std::nullopt;
  }
  if (!DigestEqual(snap.manifest_digest,
                   compute_manifest_digest(snap.units, snap.export_routes))) {
    return std::nullopt;
  }
  if (daemon_is_server_process()) {
    auto pt_blob = std::make_shared<ProgramTablesBlob>();
    const std::string_view prog_bytes(bytes.data() + snap.prog_offset,
                                      snap.prog_size);
    if (decode_program_tables(prog_bytes, *pt_blob)) {
      snap.decoded_prog_tables = std::move(pt_blob);
    }
    const size_t raw_size = bytes.size();
    snap.shared_raw_bytes =
        std::make_shared<const std::string>(std::move(bytes));
    DaemonStoreStdSnapshot(secret, expected_context_digest, computed_mac,
                           raw_size, snap);
  } else {
    snap.raw_bytes = std::move(bytes);
  }
  return snap;
}

bool verify_std_snapshot_file_fresh(const Digest& expected_blake3,
                                    const FileStatMeta& expected_stat,
                                    uint32_t expected_size,
                                    int64_t stored_at_ns,
                                    const fs::path& full_path, int64_t now_ns,
                                    FileStatMeta& out_stat) {
  const auto st = QueryFileStat(full_path);
  if (!st) {
    return false;
  }
  out_stat = *st;
  if (*st == expected_stat && snapshot_stat_is_clean(*st, now_ns) &&
      stored_at_ns > 0 &&
      (stored_at_ns - std::max(st->mtime_ns, st->ctime_ns)) >=
          stat_index_racily_clean_ns) {
    return true;
  }
  // Inside the 2s racily-clean window or mtime/ctime drifted: verify exact file
  // bytes via BLAKE3.
  if (st->size != expected_size) {
    return false;
  }
  const auto read = ReadBounded(full_path, source_size_limit());
  if (read.status != BoundedRead::kOk || read.text.size() != expected_size) {
    return false;
  }
  Hasher h;
  h.update(read.text);
  return DigestEqual(h.digest(), expected_blake3);
}

bool verify_std_snapshot_unit_fresh(const StdSnapshotUnitIndex& entry,
                                    const fs::path& full_path, int64_t now_ns,
                                    FileStatMeta& out_stat) {
  return verify_std_snapshot_file_fresh(entry.source_blake3, entry.stat,
                                        entry.source_size, entry.stored_at_ns,
                                        full_path, now_ns, out_stat);
}

}  // namespace crux
