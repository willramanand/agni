#include "cache/snapshot/PackageStore.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SnapshotWriter.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "daemon.hpp"
#include "daemon/SnapshotCache.hpp"
#include "language/Capabilities.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace fs = std::filesystem;

using snapshot_internal::AppendU32Le;
using snapshot_internal::BinReader;
using snapshot_internal::BinWriter;
using snapshot_internal::PtrLookup;
using snapshot_internal::ReadSourceStamp;
using snapshot_internal::ReadU32LeRaw;
using snapshot_internal::SerializeSnapshotImpl;
using snapshot_internal::ValidExportRelPath;
using snapshot_internal::WriteSourceStamp;

namespace {

constexpr std::string_view kPkgSnapshotMacDomain = "crux-pkg-cxpkgmod-mac-1\n";
constexpr std::string_view kPkgSnapshotCtxDomain = "crux-pkg-cxpkgmod-ctx-1\n";

}  // namespace

Digest PackageSnapshotContextDigest(
    std::string_view summary_context, std::string_view package_id,
    const fs::path& package_root,
    const std::vector<PackageSnapshotDep>& upstream_deps) {
  Hasher h;
  h.Update(kPkgSnapshotCtxDomain);
  h.Update(std::to_string(kStdSnapshotVersion)).Update("\n");
  h.Update(std::to_string(kPkgSnapshotVersion)).Update("\n");
  h.Update(std::to_string(summary_context.size()))
      .Update(":")
      .Update(summary_context)
      .Update("\n");
  h.Update(std::to_string(package_id.size()))
      .Update(":")
      .Update(package_id)
      .Update("\n");
  const std::string root_str = package_root.generic_string();
  h.Update(std::to_string(root_str.size()))
      .Update(":")
      .Update(root_str)
      .Update("\n");
  if (k_StrictCapabilityPromises) {
    h.Update("strict_cap_promises=1\n");
  }
  const Digest surface_ctx = PackageSurfaceContextDigest(
      Digest{}, summary_context, package_id, package_root, upstream_deps);
  h.Update(surface_ctx.data(), surface_ctx.size());
  return h.GetDigest();
}

bool PackageInputsFresh(const PackageSnapshot& snapshot, const fs::path& root,
                        const fs::path& package_root, int64_t now_ns,
                        std::unordered_map<std::string, Digest>& verified) {
  auto fresh = [&](const PackageSourceInput& input, const fs::path& base) {
    FileStatMeta stat{};
    return !base.empty() &&
           VerifyStdSnapshotFileFresh(input.source_blake3, input.stat,
                                      static_cast<uint32_t>(input.stat.m_Size),
                                      input.stored_at_ns, base / input.rel_path,
                                      now_ns, stat);
  };
  for (const auto& input : snapshot.facade_inputs) {
    if (!fresh(input, package_root)) {
      return false;
    }
  }
  for (const auto& input : snapshot.std_inputs) {
    if (auto it = verified.find(input.rel_path); it != verified.end()) {
      if (!DigestEqual(it->second, input.source_blake3)) {
        return false;
      }
      continue;
    }
    if (!fresh(input, root)) {
      return false;
    }
    verified.emplace(input.rel_path, input.source_blake3);
  }
  return true;
}

std::optional<std::string> SerializePackageSnapshot(
    const Digest& secret, const Digest& context_digest,
    std::string_view package_id, const fs::path& package_root,
    const SplitSurfaceHash& package_surface,
    const std::vector<PackageSnapshotDep>& upstream_deps,
    const Program& program) {
  if (!program.m_PhasesComplete || !program.m_BorrowsChecked ||
      program.m_Units.empty() || package_id.empty() || package_root.empty() ||
      upstream_deps.size() > kPkgSnapshotMaxDeps) {
    return std::nullopt;
  }
  std::vector<PackageSnapshotDep> sorted_deps = upstream_deps;
  std::sort(sorted_deps.begin(), sorted_deps.end(),
            [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
              return a.package_id < b.package_id;
            });
  for (size_t i = 0; i < sorted_deps.size(); ++i) {
    if (sorted_deps[i].package_id.empty() ||
        !ValidSurfaceMask(sorted_deps[i].consumed_mask) ||
        sorted_deps[i].package_id == package_id ||
        (i > 0 && sorted_deps[i - 1].package_id == sorted_deps[i].package_id)) {
      return std::nullopt;
    }
  }

  std::unordered_set<size_t> owned_set;
  std::vector<size_t> owned_indices;
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    const auto& u = *program.m_Units[i];
    if (!u.m_ShippedStd && u.m_PackageId == package_id) {
      owned_set.insert(i);
      owned_indices.push_back(i);
    }
  }
  if (owned_indices.empty()) {
    return std::nullopt;
  }

  const PtrLookup ptrs = PtrLookup::BuildFiltered(program, owned_set, true);
  const auto inner_bundle =
      SerializeSnapshotImpl(secret, context_digest, program, package_root, ptrs,
                            owned_indices, nullptr, true);
  if (!inner_bundle || inner_bundle->size() > kStdSnapshotMaxBytes) {
    if (const auto trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
        trace && *trace == "1") {
      std::fprintf(
          stderr,
          "[pkg-snap] serialize_snapshot_impl failed for %.*s (ok=%d)\n",
          static_cast<int>(package_id.size()), package_id.data(),
          inner_bundle ? 1 : 0);
    }
    return std::nullopt;
  }

  // A cached package can carry a concrete enum whose generic parameter
  // refers to a byte offset in a std unit. Even a private edit can shift
  // that offset. Include transitively loaded sources and bypassed facades.
  const auto& std_root = ShippedStdRoot();
  if (std_root.empty()) {
    return std::nullopt;
  }
  std::map<std::string, PackageSourceInput> std_inputs, facade_inputs;
  const int64_t stored = StdSnapshotNowNs();
  auto add_input = [&](auto& inputs, const fs::path& base, const fs::path& path,
                       std::string_view text,
                       std::optional<FileStatMeta> stat) {
    const std::string rel = path.lexically_relative(base).generic_string();
    if (!ValidExportRelPath(rel) ||
        text.size() > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    Hasher hash;
    hash.Update(text);
    const Digest digest = hash.GetDigest();
    if (const auto prev = inputs.find(rel); prev != inputs.end()) {
      return DigestEqual(digest, prev->second.source_blake3);
    }
    // Only metadata captured with the source may authorize a stat-only hit.
    // Facades retained as embedded bytes have no such read-time metadata.
    const int64_t stamp_time = stat ? stored : 0;
    if (!stat) {
      stat = QueryFileStat(path);
    }
    if (!stat || stat->m_Size != text.size()) {
      return false;
    }
    inputs.emplace(rel, PackageSourceInput{rel, digest, *stat, stamp_time});
    return inputs.size() <= kStdSnapshotMaxUnits;
  };
  for (const auto& u : program.m_Units) {
    if (u->m_ShippedStd &&
        (!u->m_Source || !add_input(std_inputs, std_root, u->m_Source->m_Path,
                                  u->m_Source->m_Text, u->m_Origin.m_ReadStat))) {
      return std::nullopt;
    }
    for (const auto& file : u->m_Embedded) {
      const auto rel = fs::path(file.m_Path).lexically_relative(std_root);
      if (!rel.empty() && *rel.begin() != "..") {
        if (!add_input(std_inputs, std_root, file.m_Path, file.m_Bytes,
                       std::nullopt)) {
          return std::nullopt;
        }
      } else if (u->m_PackageId == package_id &&
                 !add_input(facade_inputs, package_root, file.m_Path, file.m_Bytes,
                            std::nullopt)) {
        // Never publish a package with an unbound re-export.
        return std::nullopt;
      }
    }
  }

  BinWriter pw;
  pw.WriteRawString(package_id);
  pw.Bytes(package_surface.m_Decl.data(), k_HashSize);
  pw.Bytes(package_surface.m_Layout.data(), k_HashSize);
  pw.Bytes(package_surface.m_BorrowExport.data(), k_HashSize);
  pw.Bytes(package_surface.m_InlineBody.data(), k_HashSize);
  pw.WriteVarUint(sorted_deps.size());
  for (const auto& dep : sorted_deps) {
    pw.WriteRawString(dep.package_id);
    pw.Bytes(dep.surface_key.data(), k_HashSize);
    pw.WriteU8(dep.consumed_mask);
    pw.WriteU8(dep.replace_bit ? 1u : 0u);
    pw.Bytes(dep.surface.m_Decl.data(), k_HashSize);
    pw.Bytes(dep.surface.m_Layout.data(), k_HashSize);
    pw.Bytes(dep.surface.m_BorrowExport.data(), k_HashSize);
    pw.Bytes(dep.surface.m_InlineBody.data(), k_HashSize);
  }
  for (const auto* inputs : {&std_inputs, &facade_inputs}) {
    pw.WriteVarUint(inputs->size());
    for (const auto& [_, input] : *inputs) {
      WriteSourceStamp(pw, input);
    }
  }
  pw.WriteU32(static_cast<uint32_t>(inner_bundle->size()));
  pw.Bytes(inner_bundle->data(), inner_bundle->size());
  if (pw.failed_ ||
      kStdSnapshotHeaderBytes + pw.buf_.size() > kStdSnapshotMaxBytes) {
    return std::nullopt;
  }

  std::string out;
  out.reserve(kStdSnapshotHeaderBytes + pw.buf_.size());
  out.append(kPkgSnapshotMagic, sizeof(kPkgSnapshotMagic));
  AppendU32Le(out, kPkgSnapshotVersion);
  AppendU32Le(out, 0u);
  out.append(k_HashSize, '\0');
  out.append(pw.buf_);

  Hasher mh(secret);
  mh.Update(kPkgSnapshotMacDomain)
      .Update(std::string_view(out.data(), 16))
      .Update(std::string_view(out.data() + kStdSnapshotHeaderBytes,
                               out.size() - kStdSnapshotHeaderBytes));
  const Digest mac = mh.GetDigest();
  std::memcpy(out.data() + 16, mac.data(), k_HashSize);
  return out;
}

std::optional<PackageSnapshot> ParsePackageSnapshot(
    const Digest& secret, std::string_view expected_package_id,
    const Digest& expected_context_digest, std::string bytes,
    size_t max_bytes) {
  max_bytes = std::min(max_bytes, kStdSnapshotMaxBytes);
  if (bytes.size() < kStdSnapshotHeaderBytes || bytes.size() > max_bytes ||
      std::memcmp(bytes.data(), kPkgSnapshotMagic, sizeof(kPkgSnapshotMagic)) !=
          0) {
    return std::nullopt;
  }
  const uint32_t version = ReadU32LeRaw(bytes.data() + 8);
  const uint32_t flags = ReadU32LeRaw(bytes.data() + 12);
  if (version != kPkgSnapshotVersion || flags != 0) {
    return std::nullopt;
  }
  Digest recorded_mac{};
  std::memcpy(recorded_mac.data(), bytes.data() + 16, k_HashSize);
  const std::string_view header16(bytes.data(), 16);
  const std::string_view payload(bytes.data() + kStdSnapshotHeaderBytes,
                                 bytes.size() - kStdSnapshotHeaderBytes);
  Hasher mh(secret);
  mh.Update(kPkgSnapshotMacDomain).Update(header16).Update(payload);
  if (!DigestEqual(recorded_mac, mh.GetDigest())) {
    return std::nullopt;
  }

  BinReader r(payload.data(), payload.size());
  PackageSnapshot snap;
  snap.package_id = r.ReadRawString();
  if (r.failed_ || snap.package_id.empty() ||
      (!expected_package_id.empty() &&
       snap.package_id != expected_package_id)) {
    return std::nullopt;
  }
  if (!r.ReadBytes(snap.package_surface.m_Decl.data(), k_HashSize) ||
      !r.ReadBytes(snap.package_surface.m_Layout.data(), k_HashSize) ||
      !r.ReadBytes(snap.package_surface.m_BorrowExport.data(), k_HashSize) ||
      !r.ReadBytes(snap.package_surface.m_InlineBody.data(), k_HashSize)) {
    return std::nullopt;
  }
  const size_t dep_count = r.Count(kPkgSnapshotMaxDeps, 130);
  if (r.failed_) {
    return std::nullopt;
  }
  snap.upstream_deps.resize(dep_count);
  for (size_t i = 0; i < dep_count; ++i) {
    auto& dep = snap.upstream_deps[i];
    dep.package_id = r.ReadRawString();
    if (!r.ReadBytes(dep.surface_key.data(), k_HashSize)) {
      return std::nullopt;
    }
    dep.consumed_mask = r.ReadU8();
    const uint8_t rep_byte = r.ReadU8();
    if (!r.ReadBytes(dep.surface.m_Decl.data(), k_HashSize) ||
        !r.ReadBytes(dep.surface.m_Layout.data(), k_HashSize) ||
        !r.ReadBytes(dep.surface.m_BorrowExport.data(), k_HashSize) ||
        !r.ReadBytes(dep.surface.m_InlineBody.data(), k_HashSize)) {
      return std::nullopt;
    }
    if (r.failed_ || dep.package_id.empty() ||
        dep.package_id == snap.package_id ||
        !ValidSurfaceMask(dep.consumed_mask) ||
        (rep_byte != 0 && rep_byte != 1) ||
        (i > 0 && !(snap.upstream_deps[i - 1].package_id < dep.package_id))) {
      return std::nullopt;
    }
    dep.replace_bit = (rep_byte == 1);
  }
  for (auto* inputs : {&snap.std_inputs, &snap.facade_inputs}) {
    const size_t count = r.Count(kStdSnapshotMaxUnits, k_HashSize + 57);
    if (r.failed_) {
      return std::nullopt;
    }
    (*inputs).resize(count);
    for (size_t i = 0; i < count; ++i) {
      auto& file = (*inputs)[i];
      if (!ReadSourceStamp(r, file) ||
          file.stat.m_Size > std::numeric_limits<uint32_t>::max() ||
          (i > 0 && (*inputs)[i - 1].rel_path >= file.rel_path)) {
        return std::nullopt;
      }
    }
  }
  const uint32_t bundle_size = r.ReadU32();
  if (r.failed_ || bundle_size < kStdSnapshotHeaderBytes ||
      bundle_size != r.Remaining()) {
    return std::nullopt;
  }
  std::string bundle_bytes(bundle_size, '\0');
  if (!r.ReadBytes(bundle_bytes.data(), bundle_size) || r.failed_ ||
      r.Remaining() != 0) {
    return std::nullopt;
  }
  auto parsed_bundle = ParseStdSnapshot(secret, expected_context_digest,
                                        std::move(bundle_bytes), max_bytes);
  if (!parsed_bundle) {
    return std::nullopt;
  }
  snap.bundle = std::move(*parsed_bundle);
  return snap;
}

std::optional<PackageSnapshot> ReadPackageSnapshot(
    const Digest& secret, std::string_view expected_package_id,
    const Digest& expected_context_digest, const fs::path& file,
    size_t max_bytes) {
  max_bytes = std::min(max_bytes, kStdSnapshotMaxBytes);
  if (daemon_is_server_process()) {
    PackageSnapshotLookup lookup;
    if (DaemonLookupPackageSnapshot(file, secret, expected_package_id,
                                    expected_context_digest, max_bytes,
                                    lookup)) {
      return std::move(lookup.snapshot);
    }
    std::optional<FileStatMeta> pre_stat = lookup.stat;
    std::optional<std::string> raw = std::move(lookup.fresh_bytes);
    std::optional<Digest> disk_digest = lookup.fresh_digest;
    std::optional<FileStatMeta> post_stat = lookup.stat;
    if (!raw) {
      pre_stat = QueryFileStat(file);
      raw = ReadRegularCacheFile(file, "package snapshot file", max_bytes);
      if (!raw) {
        return std::nullopt;
      }
      post_stat = QueryFileStat(file);
      disk_digest = HashBytes(*raw);
    } else if (!disk_digest) {
      disk_digest = HashBytes(*raw);
    }
    auto parsed = ParsePackageSnapshot(secret, expected_package_id,
                                       expected_context_digest, std::move(*raw),
                                       max_bytes);
    if (parsed && pre_stat && post_stat && *pre_stat == *post_stat &&
        disk_digest) {
      DaemonStorePackageSnapshot(file, secret, expected_package_id,
                                 expected_context_digest, *post_stat,
                                 *disk_digest, *parsed);
    }
    return parsed;
  }
  const auto raw =
      ReadRegularCacheFile(file, "package snapshot file", max_bytes);
  if (!raw) {
    return std::nullopt;
  }
  return ParsePackageSnapshot(secret, expected_package_id,
                              expected_context_digest, *raw, max_bytes);
}

bool WritePackageSnapshot(const fs::path& dir, std::string_view filename,
                          const std::string& bytes) {
  return WriteRegularCacheFile(dir, filename, "package snapshot", bytes);
}

}  // namespace Agni
