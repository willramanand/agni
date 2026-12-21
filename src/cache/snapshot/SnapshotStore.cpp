#include "cache/snapshot/SnapshotStore.hpp"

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

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/StatIndex.hpp"
#include "daemon.hpp"
#include "daemon/SnapshotCache.hpp"
#include "language/Capabilities.hpp"
#include "model/Arena.hpp"
#include "model/Module.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"

namespace Agni {
// Every route the loader can discover must fit the persisted format.
static_assert(k_ModuleExportHopLimit == kStdSnapshotMaxExportHops);

namespace fs = std::filesystem;

using snapshot_internal::AstReader;
using snapshot_internal::BinReader;
using snapshot_internal::ComputeManifestDigest;
using snapshot_internal::ComputeSnapshotMac;
using snapshot_internal::DecodeProgramTables;
using snapshot_internal::ProgramTablesBlob;
using snapshot_internal::ReadSourceStamp;
using snapshot_internal::ReadU32LeRaw;
using snapshot_internal::ValidExportToken;

namespace {

constexpr std::string_view kSnapshotCtxDomain = "crux-std-cxmod-ctx-1\n";
bool AsciiIequals(std::string_view a, std::string_view b) {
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

std::string MakeExportKey(std::string_view from_module,
                          std::string_view symbol_name) {
  std::string key;
  key.reserve(from_module.size() + 1 + symbol_name.size());
  key.append(from_module);
  key.push_back('\x1f');
  key.append(symbol_name);
  return key;
}

}  // namespace

bool StdSnapshotEnabled() {
  if (const auto val = TryAgniEnv("STD_SNAPSHOT"); val && *val) {
    if (AsciiIequals(**val, "off") || **val == "0" ||
        AsciiIequals(**val, "false")) {
      return false;
    }
  }
  return true;
}

int64_t StdSnapshotNowNs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

namespace {
bool SnapshotStatIsClean(const FileStatMeta& st, int64_t now_ns) {
  if (st.m_FileIdLo == 0 && st.m_FileIdHi == 0) {
    return false;
  }
  const int64_t newest_ns = std::max(st.m_MtimeNs, st.m_CtimeNs);
  if (st.m_MtimeNs <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
    return false;
  }
  return (now_ns - newest_ns) >= kStatIndexRacilyCleanNs;
}
}  // namespace

Digest StdSnapshotContextDigest(std::string_view std_summary_context,
                                const fs::path& std_root) {
  Hasher h;
  h.Update(kSnapshotCtxDomain);
  h.Update(std::to_string(kStdSnapshotVersion)).Update("\n");
  h.Update(std::to_string(std_summary_context.size()))
      .Update(":")
      .Update(std_summary_context)
      .Update("\n");
  const std::string root_str = std_root.generic_string();
  h.Update(std::to_string(root_str.size()))
      .Update(":")
      .Update(root_str)
      .Update("\n");
  if (k_StrictCapabilityPromises) {
    h.Update("strict_cap_promises=1\n");
  }
  return h.GetDigest();
}

bool StdSnapshot::DecodeUnit(size_t snap_idx, const fs::path& canonical_path,
                             Source& out_source, Module& out_module,
                             std::vector<Span>& out_inactive_spans,
                             StdSnapshotUnitFixups& out_fixups) const {
  if (snap_idx >= units.size()) {
    return false;
  }
  const auto& u = units[snap_idx];
  const std::string_view raw = RawView();
  if (static_cast<size_t>(u.source_offset) + u.source_size > raw.size() ||
      static_cast<size_t>(u.blob_offset) + u.blob_size > raw.size()) {
    return false;
  }
  out_source.m_Path = canonical_path.string();
  out_source.m_Text.assign(raw.data() + u.source_offset, u.source_size);
  out_source.IndexLines();

  BinReader reader(raw.data() + u.blob_offset, u.blob_size);
  if (!reader.ReadStringTable()) {
    return false;
  }
  out_fixups = {};
  out_inactive_spans.clear();
  out_module = Module{};
  auto arena = EnsureArena(out_module);
  {
    AstArenaScope scope(arena.get());
    AstReader ar{reader, &out_fixups, nullptr, nullptr};
    ar.ReadUnitBlob(out_module, out_inactive_spans);
  }
  if (reader.failed_ || reader.Remaining() != 0) {
    return false;
  }
  // Rebuild constant_index and alias_index for O(1) lookup by user units.
  out_module.m_ConstantIndex = std::make_unique<StringUnorderedMap<size_t>>();
  out_module.m_AliasIndex = std::make_unique<StringUnorderedMap<size_t>>();
  out_module.m_ConstantIndex->reserve(out_module.m_Constants.size());
  out_module.m_AliasIndex->reserve(out_module.m_Aliases.size());
  for (size_t i = 0; i < out_module.m_Constants.size(); ++i) {
    (*out_module.m_ConstantIndex)[out_module.m_Constants[i].m_Name] = i;
  }
  for (size_t i = 0; i < out_module.m_Aliases.size(); ++i) {
    (*out_module.m_AliasIndex)[out_module.m_Aliases[i].m_Name] = i;
  }
  return true;
}

std::optional<StdSnapshot> ParseStdSnapshot(
    const Digest& secret, const Digest& expected_context_digest,
    std::string bytes, size_t max_bytes) {
  if (bytes.size() < kStdSnapshotHeaderBytes || bytes.size() > max_bytes) {
    return std::nullopt;
  }
  if (std::memcmp(bytes.data(), kStdSnapshotMagic, sizeof(kStdSnapshotMagic)) !=
      0) {
    return std::nullopt;
  }
  const uint32_t version = ReadU32LeRaw(bytes.data() + 8);
  const uint32_t flags = ReadU32LeRaw(bytes.data() + 12);
  if (version != kStdSnapshotVersion || flags != 0) {
    return std::nullopt;
  }
  Digest recorded_mac{};
  std::memcpy(recorded_mac.data(), bytes.data() + 16, k_HashSize);
  const std::string_view header16(bytes.data(), 16);
  const std::string_view payload(bytes.data() + kStdSnapshotHeaderBytes,
                                 bytes.size() - kStdSnapshotHeaderBytes);
  // Authenticate entire header + payload in constant time BEFORE parsing any
  // payload byte!
  const Digest computed_mac = ComputeSnapshotMac(secret, header16, payload);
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
  if (!r.ReadBytes(snap.context_digest.data(), k_HashSize) ||
      !r.ReadBytes(snap.manifest_digest.data(), k_HashSize)) {
    return std::nullopt;
  }
  if (!DigestEqual(snap.context_digest, expected_context_digest)) {
    return std::nullopt;
  }
  snap.prog_offset = r.ReadU32();
  snap.prog_size = r.ReadU32();
  const size_t unit_count = r.Count(kStdSnapshotMaxUnits, 32);
  if (r.failed_ ||
      static_cast<uint64_t>(snap.prog_offset) + snap.prog_size > bytes.size() ||
      snap.prog_offset < kStdSnapshotHeaderBytes) {
    return std::nullopt;
  }
  snap.units.resize(unit_count);
  snap.by_rel_path.reserve(unit_count);
  snap.by_module_name.reserve(unit_count);
  for (size_t i = 0; i < unit_count; ++i) {
    auto& u = snap.units[i];
    u.module_name = r.ReadRawString();
    if (!ReadSourceStamp(r, u)) {
      return std::nullopt;
    }
    const size_t dep_n = r.Count(kStdSnapshotMaxUnits, 1);
    if (r.failed_) {
      return std::nullopt;
    }
    u.dep_modules.resize(dep_n);
    for (size_t j = 0; j < dep_n; ++j) {
      u.dep_modules[j] = r.ReadRawString();
    }
    u.source_offset = r.ReadU32();
    u.source_size = r.ReadU32();
    u.blob_offset = r.ReadU32();
    u.blob_size = r.ReadU32();
    if (r.failed_ || u.module_name.empty() ||
        u.source_offset < kStdSnapshotHeaderBytes ||
        u.blob_offset < kStdSnapshotHeaderBytes ||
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
  const size_t route_count = r.Count(kStdSnapshotMaxExportRoutes, 16);
  if (r.failed_) {
    return std::nullopt;
  }
  snap.export_routes.resize(route_count);
  snap.by_export_key.reserve(route_count);
  for (size_t i = 0; i < route_count; ++i) {
    auto& route = snap.export_routes[i];
    route.m_FromModule = r.ReadRawString();
    route.m_SymbolName = r.ReadRawString();
    route.m_TargetModule = r.ReadRawString();
    route.m_TargetSymbol = r.ReadRawString();
    if (r.failed_ || !ValidExportToken(route.m_FromModule) ||
        !ValidExportToken(route.m_SymbolName) ||
        !ValidExportToken(route.m_TargetModule) ||
        !ValidExportToken(route.m_TargetSymbol) ||
        !snap.by_module_name.contains(route.m_TargetModule)) {
      return std::nullopt;
    }
    const size_t hop_n = r.Count(kStdSnapshotMaxExportHops, 48);
    if (r.failed_ || hop_n == 0) {
      return std::nullopt;
    }
    route.m_Hops.resize(hop_n);
    for (size_t j = 0; j < hop_n; ++j) {
      auto& hop = route.m_Hops[j];
      hop.m_ModuleName = r.ReadRawString();
      if (!ReadSourceStamp(r, hop)) {
        return std::nullopt;
      }
      hop.m_SourceSize = r.ReadU32();
      if (r.failed_ || !ValidExportToken(hop.m_ModuleName)) {
        return std::nullopt;
      }
    }
    if (i > 0) {
      const auto& prev = snap.export_routes[i - 1];
      if (std::tie(prev.m_FromModule, prev.m_SymbolName) >=
          std::tie(route.m_FromModule, route.m_SymbolName)) {
        return std::nullopt;
      }
    }
    if (!snap.by_export_key
             .emplace(MakeExportKey(route.m_FromModule, route.m_SymbolName), i)
             .second) {
      return std::nullopt;
    }
  }
  if (r.failed_) {
    return std::nullopt;
  }
  if (!DigestEqual(snap.manifest_digest,
                   ComputeManifestDigest(snap.units, snap.export_routes))) {
    return std::nullopt;
  }
  if (daemon_is_server_process()) {
    auto pt_blob = std::make_shared<ProgramTablesBlob>();
    const std::string_view prog_bytes(bytes.data() + snap.prog_offset,
                                      snap.prog_size);
    if (DecodeProgramTables(prog_bytes, *pt_blob)) {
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

bool VerifyStdSnapshotFileFresh(const Digest& expected_blake3,
                                const FileStatMeta& expected_stat,
                                uint32_t expected_size, int64_t stored_at_ns,
                                const fs::path& full_path, int64_t now_ns,
                                FileStatMeta& out_stat) {
  const auto st = QueryFileStat(full_path);
  if (!st) {
    return false;
  }
  out_stat = *st;
  if (*st == expected_stat && SnapshotStatIsClean(*st, now_ns) &&
      stored_at_ns > 0 &&
      (stored_at_ns - std::max(st->m_MtimeNs, st->m_CtimeNs)) >=
          kStatIndexRacilyCleanNs) {
    return true;
  }
  // Inside the 2s racily-clean window or mtime/ctime drifted: verify exact file
  // bytes via BLAKE3.
  if (st->m_Size != expected_size) {
    return false;
  }
  const auto read = ReadBounded(full_path, SourceSizeLimit());
  if (read.m_Status != BoundedRead::Status::Ok || read.m_Text.size() != expected_size) {
    return false;
  }
  Hasher h;
  h.Update(read.m_Text);
  return DigestEqual(h.GetDigest(), expected_blake3);
}

bool VerifyStdSnapshotUnitFresh(const StdSnapshotUnitIndex& entry,
                                const fs::path& full_path, int64_t now_ns,
                                FileStatMeta& out_stat) {
  return VerifyStdSnapshotFileFresh(entry.source_blake3, entry.stat,
                                    entry.source_size, entry.stored_at_ns,
                                    full_path, now_ns, out_stat);
}

}  // namespace Agni
