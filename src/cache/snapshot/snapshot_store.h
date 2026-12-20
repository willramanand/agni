#ifndef AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_STORE_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_STORE_H_

// Phase 8A: MAC-verified binary pre-compiled stdlib snapshot (`std.cxmod`) in
// `AGNI_STD_CACHE`.
//
// Stores a self-contained, position-independent binary bundle of checked &
// borrow-checked `shipped_std` units (source text + target-selected, checked
// `Module` AST + borrow results + `Program`-level
// nominal/conformance/layout/body-check tables) under
// `<std_cache>/snapshot/<ctx_key>.cxmod`.
//
// Security & soundness invariants:
//   - Magic `"CXMD01\0\0"`, version `std_snapshot_version`, keyed BLAKE3 MAC
//   verified in
//     constant time over the entire header + payload BEFORE parsing any payload
//     byte.
//   - Hard file size cap (`std_snapshot_max_bytes = 64 MiB`), unit cap
//   (`4096`), string cap,
//     AST recursion depth cap (`512`), and EVERY count bounded against
//     remaining bytes BEFORE any `.reserve(...)`.
//   - Every hydrated `shipped_std` file is freshness-verified against disk
//   (`FileStatMeta` outside
//     the 2s racily-clean window, or full BLAKE3 byte comparison inside the 2s
//     window). Any edit, corruption, truncation, oversize file, symlink, or
//     pointer/bounds mismatch falls back silently to normal `.agni` loading and
//     self-heals on publish.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "base/file_metadata.h"
#include "base/string_hash.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
#include "model/module.h"
#include "model/program.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

// Returns false when `AGNI_STD_SNAPSHOT` (fallback `CRUX_STD_SNAPSHOT`) is
// `"off"`, `"0"`, or `"false"`; true otherwise.
bool std_snapshot_enabled();

// Current wall-clock timestamp in Unix nanoseconds (for 2s racily-clean
// freshness checks).
int64_t std_snapshot_now_ns();

// Computes the full context digest keying a snapshot (binds
// `std_summary_context` + canonical `std_root` path + snapshot format version).
Digest std_snapshot_context_digest(std::string_view std_summary_context,
                                   const std::filesystem::path& std_root);

struct StdSnapshotExportHop {
  std::string module_name;
  std::string rel_path;  // forward-slash path relative to `std_root`
  Digest source_blake3{};
  FileStatMeta stat{};
  uint32_t source_size = 0;
  int64_t stored_at_ns = 0;
};

struct StdSnapshotExportRoute {
  std::string from_module;
  std::string symbol_name;
  std::string target_module;
  std::string target_symbol;
  std::vector<StdSnapshotExportHop> hops;
};

struct StdSnapshotUnitIndex {
  std::string module_name;
  std::string rel_path;  // forward-slash path relative to `std_root`
  std::string runtime_path;
  Digest source_blake3{};
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  std::vector<std::string> dep_modules;
  uint32_t source_offset = 0;
  uint32_t source_size = 0;
  uint32_t blob_offset = 0;
  uint32_t blob_size = 0;
};

struct StdSnapshotHydration {
  bool any_stale_on_disk = false;
  // Indexed by `program.units` index (only populated for hydrated units).
  std::vector<std::optional<StdSnapshotUnitFixups>> unit_fixups;
  std::vector<StdSnapshotExportRoute> export_routes;
};

// NOLINTNEXTLINE(bugprone-exception-escape): StringUnorderedMap move allocates
// on MSVC
struct StdSnapshot {
  Digest context_digest{};
  Digest manifest_digest{};
  std::string raw_bytes;
  std::vector<StdSnapshotUnitIndex> units;
  StringUnorderedMap<size_t> by_rel_path;
  StringUnorderedMap<size_t> by_module_name;
  std::vector<StdSnapshotExportRoute> export_routes;
  StringUnorderedMap<size_t> by_export_key;
  uint32_t prog_offset = 0;
  uint32_t prog_size = 0;
  // Daemon in-memory snapshot cache: shares authenticated raw bytes &
  // pre-decoded program tables across warm requests without copying megabytes
  // or re-parsing tables.
  std::shared_ptr<const std::string> shared_raw_bytes;
  std::shared_ptr<const void> decoded_prog_tables;

  [[nodiscard]] std::string_view raw_view() const noexcept {
    if (!raw_bytes.empty()) {
      return raw_bytes;
    }
    if (shared_raw_bytes) {
      return *shared_raw_bytes;
    }
    return {};
  }

  [[nodiscard]] const StdSnapshotExportRoute* find_export_route(
      std::string_view from_module, std::string_view symbol_name) const {
    std::string key;
    key.reserve(from_module.size() + 1 + symbol_name.size());
    key.append(from_module);
    key.push_back('\x1f');
    key.append(symbol_name);
    if (const auto it = by_export_key.find(key); it != by_export_key.end()) {
      return &export_routes[it->second];
    }
    return nullptr;
  }

  [[nodiscard]] std::optional<size_t> find_rel_path(
      std::string_view rel) const {
    if (const auto it = by_rel_path.find(rel); it != by_rel_path.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<size_t> find_module(
      std::string_view module_name) const {
    if (const auto it = by_module_name.find(module_name);
        it != by_module_name.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  // Thread-safe: decodes unit `snap_idx` from the authenticated `raw_bytes`
  // buffer into `out_source`, `out_module`, `out_inactive_spans`, and
  // `out_fixups`.
  [[nodiscard]] bool decode_unit(size_t snap_idx,
                                 const std::filesystem::path& canonical_path,
                                 Source& out_source, Module& out_module,
                                 std::vector<Span>& out_inactive_spans,
                                 StdSnapshotUnitFixups& out_fixups) const;
};

// Verifies magic, version, flags, size cap, keyed BLAKE3 MAC, context digest,
// manifest digest, and parses the snapshot unit index table. Returns nullopt on
// any mismatch or corruption.
std::optional<StdSnapshot> parse_std_snapshot(
    const Digest& secret, const Digest& expected_context_digest,
    std::string bytes, size_t max_bytes = std_snapshot_max_bytes);

// Verifies that on-disk `full_path` still matches `entry` (stat match outside
// 2s racily-clean window, or full BLAKE3 verification inside the 2s window).
bool verify_std_snapshot_file_fresh(const Digest& expected_blake3,
                                    const FileStatMeta& expected_stat,
                                    uint32_t expected_size,
                                    int64_t stored_at_ns,
                                    const std::filesystem::path& full_path,
                                    int64_t now_ns, FileStatMeta& out_stat);
bool verify_std_snapshot_unit_fresh(const StdSnapshotUnitIndex& entry,
                                    const std::filesystem::path& full_path,
                                    int64_t now_ns, FileStatMeta& out_stat);

// Finalizes snapshot hydration after `load_program` finishes:
// - Verifies transitive hydration consistency atomically (if any stdlib unit
// fails fixup, was
//   stale on disk, or depends on an unhydrated unit, cancels hydration for
//   EVERY unit and returns 0 so the caller reloads cleanly from source without
//   partial state or budget double-counting).
// - Applies all per-unit pointer fixups and hydrates `Program`-level tables
// (structures,
//   enumerations, instances, tuples, closure envs, result shapes, layouts,
//   depths, conformances, associated types/consts, conformance methods/homes,
//   sealed_methods, const_functions, non_root_body_checks, has_const_for)
//   filtered strictly to the live hydrated unit set.
// Returns the number of hydrated `shipped_std` units (0 on fallback).
size_t hydrate_std_snapshot_program(Program& program,
                                    const StdSnapshot& snapshot);

// G5.0: hydrate's first async step: attaches a decoded async fn's poll (moved
// into `program.async_polls`). False (hydrate falls back) for a fn that is not
// async or already has a poll (a duplicate entry), or a missing poll. Exposed
// for tests.
bool attach_std_async_poll(Program& program,
                           StdSnapshotUnitFixups::AsyncFnFixup& fixup);

// Serializes all checked `shipped_std` units & pure-std `Program` tables from
// `program` (optionally union-merging untouched valid units from
// `existing_to_merge`) into a MAC-signed `std.cxmod` byte buffer. Returns
// nullopt if any unit is un-snapshotable or size exceeds cap.
std::optional<std::string> serialize_std_snapshot(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const std::filesystem::path& std_root,
    const StdSnapshot* existing_to_merge = nullptr);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_STORE_H_
