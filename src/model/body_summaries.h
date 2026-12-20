#ifndef AGNI_SRC_MODEL_BODY_SUMMARIES_H_
#define AGNI_SRC_MODEL_BODY_SUMMARIES_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "model/ast.h"
#include "model/body_effects.h"
#include "model/body_summary.h"
#include "model/function.h"
#include "model/summary_stale.h"
#include "model/surface_hash.h"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Program;

// Empty if the body can be reused, otherwise the reason to check it again.
std::string_view SummaryExclusion(const Function& f);

// A function whose body a summary may skip: not generic (instances clone
// checked bodies), not a const fn (constants run it), not async / gen (the
// frame transform needs it), no closure, and not shaped like an inline
// projection (importers inline its checked body, D787).
bool SummaryPlainFunction(const Function& f);

struct SummaryObservation {
  std::string_view lookup = "not_checked";
  std::string_view collection = "written";
  std::map<std::string_view, uint64_t> excluded;
  std::unordered_map<std::string, BodyEffects> functions;
  std::string first_function;
  SummaryEffect first = SummaryEffect::kCount;
  // A borrow worker writes only its unit. Merge after the final pass, never
  // from a failed try.
  std::vector<const Function*> borrow_reports;
  void Record(const Function& function, BodyEffects effects);
};
struct SummaryReport {
  uint64_t units_tainted = 0;
  uint64_t fns_tainted = 0;
  std::string json;
  std::string explanation;
};

// Per-build summary state the checker and borrow checker consult
// (Program::body_summaries). Slice 2: as the loader's BodySkips, a unit whose
// source key has a summary lexes its recorded plain bodies as lazy
// placeholders. A lazy unit that then takes no summary parses them at
// EnterUnit (no pass before a unit's bodies reads a plain free fn's body); one
// that fails to parse alone returns SummaryStale.
struct BodySummaries final : BodySkips {
  Digest secret{};
  std::string context;  // check context folded into each prediction
  // Phase 3A: project-independent check context & hydrated summaries for
  // `shipped_std` units.
  std::string std_context;
  std::unordered_map<std::string, const UnitSummary*>
      by_predict;  // raw digest bytes
  std::unordered_map<std::string, const UnitSummary*>
      by_source;  // raw digest bytes
  std::unordered_map<std::string, const UnitSummary*> std_by_predict;
  std::unordered_map<std::string, const UnitSummary*> std_by_source;
  SummaryFile loaded;
  SummaryFile std_loaded;
  bool read = true;  // false: record only (the retry after SummaryStale)
  bool stale = false;
  bool trace = false;
  std::string_view miss = "prediction_miss";
  BodyEffects active_effects;  // the checker processes plain bodies serially
  std::vector<SummaryObservation> observations;  // empty unless tracing
  SummaryReport Report(const Program& program, bool explain) const;
  // By unit index, sized at Begin():
  std::vector<const UnitSummary*>
      used;                     // the summary a skipped unit took, else null
  std::vector<Digest> predict;  // the prediction computed before its bodies
  std::vector<Digest>
      std_predict;  // project-independent prediction for `shipped_std` units
  std::vector<uint8_t>
      used_std;  // 1 if unit took a hydrated global stdlib summary
  std::vector<uint8_t> tainted;  // a plain body reported or had an effect
  std::size_t current = 0;       // unit whose bodies run (checker run())
  uint64_t skipped_units = 0;
  uint64_t std_skipped_units = 0;
  // P2 a4b: the predictions (raw bytes) of the units that took a summary so
  // far.
  std::unordered_set<std::string> taken;
  std::unordered_set<std::string> std_taken;
  uint64_t lazy_parsed = 0;  // lazy bodies a non-skipped unit had to parse
  mutable std::unordered_map<const Source*, Digest>
      source_keys;  // computed once per source
  mutable std::unordered_map<const Source*, Digest> std_source_keys;
  // P2 b3: the loader's prefetch workers ask SkippedBodies() from several
  // threads at once.
  mutable std::mutex source_keys_lock;
  BodySummaries() = default;
  BodySummaries(const BodySummaries&) = delete;
  BodySummaries& operator=(const BodySummaries&) = delete;
  ~BodySummaries() = default;
  // Optional L4.2 effect replay hook invoked per recorded effect when applying
  // a unit summary.
  std::function<bool(const RecordedEffect&)> replay_effect;
  // Optional L4.4 upstream split surface + replace-bit snapshot keyed by raw
  // unit_key bytes.
  std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>
      current_surface_states;
  std::unordered_map<std::string, size_t> unit_by_skey;
  uint64_t split_surface_cutoffs = 0;
  uint64_t split_surface_invalidations = 0;
  std::vector<std::vector<SurfaceDependency>> recorded_surface_deps;
  // L4.2 effect capture & replay state (serially mutated per plain body).
  std::vector<std::vector<RecordedEffect>> recorded;
  std::vector<std::unordered_set<std::string>> recorded_keys;
  std::vector<std::vector<std::shared_ptr<const InstanceCall>>>
      replayed_instance_calls;
  std::unordered_map<const Function*,
                     std::vector<std::shared_ptr<const InstanceCall>>>
      replayed_fn_instance_calls;
  std::vector<RecordedEffect> pending_effects;
  std::string current_plain_fn;
  bool recording_plain = false;
  bool replaying_effects = false;
  bool capture_failed = false;
  uint32_t effect_scope_depth = 0;
  uint64_t scope_entry_reg = 0;
  uint64_t scope_reg_delta = 0;
  bool CommitPendingEffects(std::size_t index);
  // After `loaded` (and optional `std_loaded`) is read (before the load): the
  // lookup tables.
  void Index();
  void Begin(const Program& program);
  std::vector<Span> SkippedBodies(const Source& source) const override;
  void ForgetSource(const Source& source) const override;
  void ClearSourceKeys() const;
  const Digest& SourceKey(const Source& source) const;
  const Digest& StdSourceKey(const Source& source) const;
  // Before unit `index`'s bodies: computes its prediction and takes a matching
  // summary, or parses the unit's lazy bodies. Returns SummaryStale on stale or
  // invalid summary data.
  [[nodiscard]] std::expected<void, SummaryStale> EnterUnit(
      Program& program, std::size_t index,
      bool (&parse_lazy_body)(Source&, Function&));
  bool Skips(std::size_t unit) const {
    return unit < used.size() && used[unit] != nullptr;
  }

 private:
  [[nodiscard]] std::expected<void, SummaryStale> TakeSummary(
      Program& program, std::size_t index);
};
// Applies the skipped units' recorded replacement bits (before the borrow
// check's fixpoint).
void ApplySummaryBits(Program& program);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_BODY_SUMMARIES_H_
