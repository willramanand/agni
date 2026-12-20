#ifndef AGNI_SRC_CACHE_SUMMARY_RECORDS_H_
#define AGNI_SRC_CACHE_SUMMARY_RECORDS_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "base/digest.h"
#include "model/body_effects.h"
#include "model/function.h"
#include "model/surface_hash.h"

namespace crux {

// Read bounds (untrusted input). The file never exceeds
// summary_size_bound(source bytes): every recorded unit and function is a unit
// / function of the program, so it is proportional to the program.
// Representation limits, not project caps.
constexpr size_t summary_unit_limit = size_t{1} << 20;
constexpr size_t summary_function_limit = size_t{1} << 24;  // per unit
constexpr size_t summary_parameter_limit = size_t{1} << 16;
constexpr size_t summary_name_limit = size_t{1} << 16;
constexpr size_t summary_size_bound(uint64_t source_bytes) {
  const uint64_t floor = uint64_t{16} << 20;
  const uint64_t scaled = source_bytes > (uint64_t{1} << 40)
                              ? (uint64_t{1} << 42)
                              : 4 * source_bytes + floor;
  return static_cast<size_t>(scaled);
}

// A recorded body span must fit 32 bits (a larger source file just records no
// spans).
constexpr uint64_t summary_offset_limit = UINT32_MAX;
// The size sidecar's own read bound (one short line).
constexpr size_t summary_size_file_bound = 256;

struct SummaryReceiverView {
  uint32_t fn_index = 0;
  bool is_synthesized = false;
  std::string link_name;
  ReceiverView view;
};
struct SummaryFunction {
  uint32_t index = 0;  // position in module.functions
  std::string name;    // link name (checked on use)
  std::vector<bool> replaces;
  // P2 b4 slice 2: the body's `{..}` bytes when it may be lexed lazily (end 0 =
  // none).
  uint32_t body_start = 0, body_end = 0;
};
struct UnitSummary {
  Digest predict{};  // keyed digest of the check context + the unit's input
                     // before its bodies
  Digest input{};    // the unit's CGU input digest after the borrow check
                     // (unit_input_digest)
  Digest source{};   // slice 2: keyed digest of the check context + the unit's
                     // path and text
  // The plain functions it skips, by index. P2 a4b: a plain function left out
  // is checked even when the unit takes its summary (an O2 CGU of another unit
  // copies its body).
  std::vector<SummaryFunction> functions;
  // P2 a4b: the predictions of the units this unit's O2 CGUs copied bodies
  // from; each must be taken by a skipped unit of this build, else this unit's
  // CGUs would miss (copy keys).
  std::vector<Digest> deps;
  // L4.2 (crux-summary-4): deterministic replayable effects recorded for this
  // unit's plain fns.
  std::vector<RecordedEffect> effects;
  // L4.4 (crux-summary-5): upstream split surface deps consumed by this unit
  // for early cutoff.
  std::vector<SurfaceDependency> surface_deps;
  // L-OWN.8 (crux-summary-5): package-internal inferred receiver views (local
  // summary only; excluded from external `interface_surface_hash` /
  // `SplitSurfaceHash`).
  std::vector<SummaryReceiverView> inferred_views;
};
struct SummaryFile {
  std::vector<UnitSummary> units;
};

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SUMMARY_RECORDS_H_
