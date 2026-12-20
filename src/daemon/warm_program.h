#ifndef AGNI_SRC_DAEMON_WARM_PROGRAM_H_
#define AGNI_SRC_DAEMON_WARM_PROGRAM_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/string_hash.h"
#include "cache/summary.h"
#include "codegen/reachability.hpp"
#include "diagnostics/diagnostic.h"
#include "model/program.h"
#include "model/unit.h"
#include "platform/file_stat.h"
#include "source/input_probe.h"
#include "source/source_file.h"

namespace crux {

// --- 4. In-memory Warm Checked Program Cache (Root & Any-Module Body Recheck
// Fast Path) ---

struct WarmUnitStamp {
  std::string canonical_path;
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  Digest compiled_raw_digest{};
  std::vector<std::tuple<std::string, FileStatMeta, Digest>> embedded_stats;
};

struct DirtyNonRootUnit {
  size_t unit_index = 0;
  FileStatMeta stat{};
  std::string source_text;
  Digest raw_digest{};
};

struct WarmProgramDiff {
  bool usable =
      false;  // false => full miss (embed/shipped_std/probe/deleted/too-large)
  bool root_dirty = false;
  std::vector<DirtyNonRootUnit>
      dirty_non_root;  // sorted by unit_index ascending
  // Clean non-root units whose mtime/ctime drifted with identical bytes (or
  // exited racy window):
  // `(unit_index, refreshed_stat, stored_at_ns_before_read)` so warm cache can
  // refresh stamp.
  std::vector<std::tuple<size_t, FileStatMeta, int64_t>> refreshed_stamps;
};

struct WarmProgramEntry {
  std::string context_key;
  std::unique_ptr<Source> root_source;
  bool root_stubbed = false;  // true after root error scrub: forces root_dirty
                              // = true on next hit
  std::unique_ptr<Program> program;
  std::vector<WarmUnitStamp> non_root_stamps;  // for units[1..N-1]
  std::vector<InputProbe>
      unique_probes;  // deduplicated from program->inputs_log
  std::vector<uint8_t> unit_had_skipped_bodies;
  // Invariant per-unit hashes for units[0..N-1] (keyed by `secret`).
  Digest secret{};
  std::vector<std::string> unit_inputs;
  std::vector<std::string> source_fingerprints;
  std::vector<std::pair<std::string, size_t>> interface_fingerprints;
  std::vector<Digest> source_digests;
  std::vector<std::string> interface_surface_hashes;
  StringUnorderedMap<std::vector<size_t>> units_by_module;
  std::optional<SummaryReachMap> cached_summary_reach;
  // Minimal BodySummaries holding `predict` digests for units with
  // `f.summary_skipped`, so reachability/instances can look up skipped bodies
  // in `cached_summary_reach` on warm hits.
  std::unique_ptr<BodySummaries> cached_body_summaries;
  // Per-unit warnings captured during the check so warm hits emit identical
  // warnings in unit order.
  std::vector<std::vector<Diagnostic>> unit_warnings;
  std::vector<Diagnostic> extra_non_root_warnings;
};

// Takes ownership of a cached warm Program matching `context_key` (if present).
std::unique_ptr<WarmProgramEntry> daemon_take_warm_program(
    const std::string& context_key);

// Captures & verifies a single unit's file stamp (and embedded file stamps)
// against its compiled bytes to reject mid-build edits before storing into
// WarmProgramCache.
bool daemon_capture_single_warm_stamp(const Unit& unit, size_t source_limit,
                                      WarmUnitStamp& out);

// Captures & verifies non-root file stamps against the exact compiled Program
// bytes to reject mid-build edits before storing into WarmProgramCache.
bool daemon_capture_warm_non_root_stamps(const Program& program,
                                         size_t source_limit,
                                         std::vector<WarmUnitStamp>& out);

// Phase 7A: Validates all embedded files, shipped_std units, and filesystem
// probes, and classifies unit 0 (`root_dirty`) and every user non-root unit
// (`dirty_non_root`) as clean or dirty (respecting the 2s racily-clean guard
// with content byte verification fallback).
bool daemon_diff_warm_program(const WarmProgramEntry& entry,
                              const Source& root_source, size_t source_limit,
                              size_t workers, WarmProgramDiff& diff);

// Validates that all non-root files, embedded files, and deduplicated
// filesystem probes still match the disk with zero dirty non-root units (legacy
// wrapper over `daemon_diff_warm_program`).
bool daemon_validate_warm_program(const WarmProgramEntry& entry,
                                  size_t source_limit, size_t workers);

// Stores (or returns) a clean WarmProgramEntry into the bounded LRU cache.
void daemon_store_warm_program(std::unique_ptr<WarmProgramEntry> entry);

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_WARM_PROGRAM_H_
