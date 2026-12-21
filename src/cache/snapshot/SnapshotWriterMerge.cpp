#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "model/Program.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::snapshot_internal {

namespace fs = std::filesystem;

void MergeExistingSnapshot(
    const Digest& context_digest, const fs::path& root_dir,
    const StdSnapshot* existing_to_merge, int64_t now_ns,
    std::map<std::string, SnapshotUnitRecord>& merged_units,
    ProgramTablesBlob& pt) {
  if (!existing_to_merge ||
      !DigestEqual(existing_to_merge->context_digest, context_digest)) {
    return;
  }
  for (const auto& eu : existing_to_merge->units) {
    if (merged_units.contains(eu.module_name)) {
      continue;
    }
    if (merged_units.size() >= kStdSnapshotMaxUnits) {
      break;
    }
    FileStatMeta dummy{};
    const fs::path full = root_dir / fs::path(eu.rel_path);
    if (!VerifyStdSnapshotUnitFresh(eu, full, now_ns, dummy)) {
      continue;
    }
    const std::string_view existing_raw = existing_to_merge->RawView();
    if (static_cast<size_t>(eu.source_offset) + eu.source_size >
            existing_raw.size() ||
        static_cast<size_t>(eu.blob_offset) + eu.blob_size >
            existing_raw.size()) {
      continue;
    }
    SnapshotUnitRecord rec;
    rec.index = eu;
    rec.source_bytes.assign(existing_raw.data() + eu.source_offset,
                            eu.source_size);
    rec.blob_bytes.assign(existing_raw.data() + eu.blob_offset, eu.blob_size);
    merged_units.emplace(eu.module_name, std::move(rec));
  }

  // Keep only existing-only units whose transitive `dep_modules` are all in
  // `merged_units`.
  bool pruned = true;
  while (pruned) {
    pruned = false;
    for (auto it = merged_units.begin(); it != merged_units.end();) {
      bool deps_ok = true;
      for (const auto& d : it->second.index.dep_modules) {
        if (!merged_units.contains(d)) {
          deps_ok = false;
          break;
        }
      }
      if (!deps_ok) {
        it = merged_units.erase(it);
        pruned = true;
      } else {
        ++it;
      }
    }
  }

  const std::string_view existing_raw = existing_to_merge->RawView();
  if (static_cast<size_t>(existing_to_merge->prog_offset) +
          existing_to_merge->prog_size >
      existing_raw.size()) {
    return;
  }
  ProgramTablesBlob ept_storage;
  const ProgramTablesBlob* ept_ptr = nullptr;
  if (existing_to_merge->raw_bytes.empty() &&
      existing_to_merge->decoded_prog_tables) {
    ept_ptr = static_cast<const ProgramTablesBlob*>(
        existing_to_merge->decoded_prog_tables.get());
  } else {
    const std::string_view ebytes(
        existing_raw.data() + existing_to_merge->prog_offset,
        existing_to_merge->prog_size);
    if (DecodeProgramTables(ebytes, ept_storage)) {
      ept_ptr = &ept_storage;
    }
  }
  if (!ept_ptr) {
    return;
  }
  const ProgramTablesBlob& ept = *ept_ptr;
  std::unordered_set<std::string> valid_mods;
  valid_mods.reserve(merged_units.size());
  for (const auto& [m, _] : merged_units) {
    valid_mods.insert(m);
  }
  pt.has_const_for = pt.has_const_for || ept.has_const_for;
  pt.alias_result_positions =
      std::max(pt.alias_result_positions, ept.alias_result_positions);
  pt.type_name_bytes_spent =
      std::max(pt.type_name_bytes_spent, ept.type_name_bytes_spent);
  MergeRawEntries(pt.struct_instances, ept.struct_instances, valid_mods);
  MergeRawEntries(pt.enum_instances, ept.enum_instances, valid_mods);
  MergeRawEntries(pt.tuple_structures, ept.tuple_structures, valid_mods);
  MergeRawEntries(pt.closure_environments, ept.closure_environments,
                  valid_mods);
  MergeRawEntries(pt.result_shapes, ept.result_shapes, valid_mods);
  for (const auto& [k, lay] : ept.nominal_layouts) {
    pt.nominal_layouts.try_emplace(k, lay);
  }
  for (const auto& [k, d] : ept.nominal_depths) {
    pt.nominal_depths.try_emplace(k, d);
  }
  MergeRawEntries(pt.conformances, ept.conformances, valid_mods);
  MergeRawEntries(pt.associated_types, ept.associated_types, valid_mods);
  MergeRawEntries(pt.associated_consts, ept.associated_consts, valid_mods);
  MergeRawEntries(pt.conformance_methods, ept.conformance_methods, valid_mods);
  MergeRawEntries(pt.conformance_homes, ept.conformance_homes, valid_mods);
  MergeRawEntries(pt.struct_interface_methods, ept.struct_interface_methods,
                  valid_mods);
  MergeRawEntries(pt.const_for_reqs, ept.const_for_reqs, valid_mods);
  MergeRawEntries(pt.generic_edges, ept.generic_edges, valid_mods);
  MergeRawEntries(pt.static_assert_reqs, ept.static_assert_reqs, valid_mods);
}

std::optional<std::string> AssembleSnapshotBytes(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const StdSnapshot* existing_to_merge,
    std::map<std::string, SnapshotUnitRecord>& merged_units,
    const ProgramTablesBlob& pt, bool trace_pkg) {
  auto fail_snap = [&](const char* why) -> std::optional<std::string> {
    if (trace_pkg) {
      std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
    }
    return std::nullopt;
  };

  // Assemble final binary file:
  //   [48B header (magic + version + flags + MAC)]
  //   [context_digest (32B) + manifest_digest (32B) + prog_offset (4B) +
  //   prog_size (4B)] [unit_index_table] [program_tables_blob] [unit
  //   source_bytes & blob_bytes ...]
  const std::string prog_blob = EncodeProgramTables(pt);
  std::vector<SnapshotUnitRecord*> ordered;
  ordered.reserve(merged_units.size());
  std::vector<StdSnapshotUnitIndex> manifest_units;
  manifest_units.reserve(merged_units.size());
  for (auto& [_, rec] : merged_units) {
    ordered.push_back(&rec);
    manifest_units.push_back(rec.index);
  }
  std::map<std::pair<std::string, std::string>, ModuleExportRoute>
      merged_routes;
  if (program.m_SnapshotHydration) {
    for (const auto& route : program.m_SnapshotHydration->export_routes) {
      if (merged_units.contains(route.m_TargetModule) && !route.m_Hops.empty() &&
          route.m_Hops.size() <= kStdSnapshotMaxExportHops) {
        merged_routes.insert_or_assign({route.m_FromModule, route.m_SymbolName},
                                       route);
      }
    }
  }
  if (existing_to_merge) {
    for (const auto& route : existing_to_merge->export_routes) {
      if (merged_units.contains(route.m_TargetModule) && !route.m_Hops.empty() &&
          route.m_Hops.size() <= kStdSnapshotMaxExportHops) {
        merged_routes.try_emplace({route.m_FromModule, route.m_SymbolName},
                                  route);
      }
    }
  }
  std::vector<ModuleExportRoute> ordered_routes;
  ordered_routes.reserve(
      std::min(merged_routes.size(), kStdSnapshotMaxExportRoutes));
  for (auto& [_, route] : merged_routes) {
    if (ordered_routes.size() >= kStdSnapshotMaxExportRoutes) {
      break;
    }
    ordered_routes.push_back(std::move(route));
  }

  const Digest manifest_digest =
      ComputeManifestDigest(manifest_units, ordered_routes);

  // Compute exact index table size first using fixed-width u32 offsets so
  // offsets are known!
  auto build_index_body =
      [&](uint32_t prog_off,
          const std::vector<std::pair<uint32_t, uint32_t>>& src_offs,
          const std::vector<std::pair<uint32_t, uint32_t>>& blob_offs) {
        BinWriter w;
        w.Bytes(context_digest.data(), k_HashSize);
        w.Bytes(manifest_digest.data(), k_HashSize);
        w.WriteU32(prog_off);
        w.WriteU32(static_cast<uint32_t>(prog_blob.size()));
        w.WriteVarUint(ordered.size());
        for (size_t i = 0; i < ordered.size(); ++i) {
          const auto& idx = ordered[i]->index;
          w.WriteRawString(idx.module_name);
          WriteSourceStamp(w, idx);
          w.WriteVarUint(idx.dep_modules.size());
          for (const auto& d : idx.dep_modules) {
            w.WriteRawString(d);
          }
          w.WriteU32(src_offs[i].first);
          w.WriteU32(src_offs[i].second);
          w.WriteU32(blob_offs[i].first);
          w.WriteU32(blob_offs[i].second);
        }
        w.WriteVarUint(ordered_routes.size());
        for (const auto& route : ordered_routes) {
          w.WriteRawString(route.m_FromModule);
          w.WriteRawString(route.m_SymbolName);
          w.WriteRawString(route.m_TargetModule);
          w.WriteRawString(route.m_TargetSymbol);
          w.WriteVarUint(route.m_Hops.size());
          for (const auto& hop : route.m_Hops) {
            w.WriteRawString(hop.m_ModuleName);
            WriteSourceStamp(w, hop);
            w.WriteU32(hop.m_SourceSize);
          }
        }
        return std::move(w.buf_);
      };

  std::vector<std::pair<uint32_t, uint32_t>> src_offs(ordered.size(), {0, 0});
  std::vector<std::pair<uint32_t, uint32_t>> blob_offs(ordered.size(), {0, 0});
  const std::string dry_index = build_index_body(0, src_offs, blob_offs);

  uint64_t cursor = kStdSnapshotHeaderBytes + dry_index.size();
  if (cursor + prog_blob.size() > kStdSnapshotMaxBytes) {
    return fail_snap("prog_blob_too_big");
  }
  const auto prog_off = static_cast<uint32_t>(cursor);
  cursor += prog_blob.size();
  for (size_t i = 0; i < ordered.size(); ++i) {
    const auto ssz = ordered[i]->source_bytes.size();
    const auto bsz = ordered[i]->blob_bytes.size();
    if (cursor + ssz + bsz > kStdSnapshotMaxBytes) {
      return fail_snap("unit_blob_too_big");
    }
    src_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(ssz)};
    cursor += ssz;
    blob_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(bsz)};
    cursor += bsz;
  }
  const std::string final_index =
      build_index_body(prog_off, src_offs, blob_offs);
  if (final_index.size() != dry_index.size()) {
    return fail_snap("index_size_drift");
  }

  std::string out;
  out.reserve(static_cast<size_t>(cursor));
  out.append(kStdSnapshotMagic, sizeof(kStdSnapshotMagic));
  AppendU32Le(out, kStdSnapshotVersion);
  AppendU32Le(out, 0u);
  out.append(k_HashSize, '\0');  // MAC placeholder at bytes 16..47
  out.append(final_index);
  out.append(prog_blob);
  for (const auto* rec : ordered) {
    out.append(rec->source_bytes);
    out.append(rec->blob_bytes);
  }
  if (out.size() > kStdSnapshotMaxBytes) {
    return std::nullopt;
  }

  const Digest mac = ComputeSnapshotMac(
      secret, std::string_view(out.data(), 16),
      std::string_view(out.data() + kStdSnapshotHeaderBytes,
                       out.size() - kStdSnapshotHeaderBytes));
  std::memcpy(out.data() + 16, mac.data(), k_HashSize);
  return out;
}

}  // namespace Agni::snapshot_internal
