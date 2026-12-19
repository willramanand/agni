#pragma once

// P2 b4 module summaries (docs/history.md#fast-builds-p2 `## Steps` b4). A unit whose
// inputs match its summary skips checking and borrow-checking its plain function bodies: the
// summary says those bodies passed with no diagnostics and no program-wide effect, and holds
// what the borrow check exports from them (each parameter's replacement bit).
//
// The summary file sits in the cache slot and may arrive in a cloned tree (untrusted): it is
// MAC'd under the per-user secret and the MAC is checked before any byte is parsed; size, unit,
// function and parameter counts are bounded; the grammar is flat (no nesting, no depth). A
// prediction is re-verified after the borrow check (the unit's full CGU input digest must equal
// the recorded one) and a skipped unit's CGU must hit the store; otherwise the build restarts
// with summaries off (SummaryStale), so a stale or wrong summary can cost time, never output.

#include "base/digest.h"
#include "build_cache.hpp"
#include "diagnostics/diagnostic.h"
#include "hash.hpp"
#include "model/ast.h"
#include "model/function.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "modules/body_skips.h"
#include "source/source_file.h"
#include "source/span.h"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
struct Program;
struct Function;
struct Partition;

// A function whose body a summary may skip: not generic (instances clone checked bodies), not a
// const fn (constants run it), not async / gen (the frame transform needs it), no closure, and
// not shaped like an inline projection (importers inline its checked body, D787).
bool summary_plain_function(const Function& f);
bool contains_const_for(const Stmt& st);

// Read bounds (untrusted input). The file never exceeds summary_size_bound(source bytes): every
// recorded unit and function is a unit / function of the program, so it is proportional to the
// program. Representation limits, not project caps.
constexpr size_t summary_unit_limit = size_t{1} << 20;
constexpr size_t summary_function_limit = size_t{1} << 24; // per unit
constexpr size_t summary_parameter_limit = size_t{1} << 16;
constexpr size_t summary_name_limit = size_t{1} << 16;
constexpr size_t summary_effect_limit = size_t{1} << 20;     // L4.2: max fx records per unit
constexpr size_t summary_effect_arg_limit = size_t{1} << 12; // L4.2: max args per fx record
constexpr size_t summary_effect_str_limit = size_t{1} << 16; // L4.2: max string/key bytes per field
constexpr size_t summary_effect_depth_limit = 32;            // L4.2: max bracket nesting depth
enum class SummaryEffect;
struct RecordedEffect {
    SummaryEffect kind{};
    std::string primary;
    std::string member;
    std::vector<std::string> args;
    bool operator==(const RecordedEffect&) const = default;
};
constexpr size_t summary_size_bound(uint64_t source_bytes) {
    const uint64_t floor = uint64_t{16} << 20;
    const uint64_t scaled =
        source_bytes > (uint64_t{1} << 40) ? (uint64_t{1} << 42) : 4 * source_bytes + floor;
    return static_cast<size_t>(scaled);
}

// A recorded body span must fit 32 bits (a larger source file just records no spans).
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
    uint32_t index = 0; // position in module.functions
    std::string name;   // link name (checked on use)
    std::vector<bool> replaces;
    // P2 b4 slice 2: the body's `{..}` bytes when it may be lexed lazily (end 0 = none).
    uint32_t body_start = 0, body_end = 0;
};
struct UnitSummary {
    Digest predict{}; // keyed digest of the check context + the unit's input before its bodies
    Digest input{};   // the unit's CGU input digest after the borrow check (unit_input_digest)
    Digest source{};  // slice 2: keyed digest of the check context + the unit's path and text
    // The plain functions it skips, by index. P2 a4b: a plain function left out is checked even
    // when the unit takes its summary (an O2 CGU of another unit copies its body).
    std::vector<SummaryFunction> functions;
    // P2 a4b: the predictions of the units this unit's O2 CGUs copied bodies from; each must be
    // taken by a skipped unit of this build, else this unit's CGUs would miss (copy keys).
    std::vector<Digest> deps;
    // L4.2 (crux-summary-4): deterministic replayable effects recorded for this unit's plain fns.
    std::vector<RecordedEffect> effects;
    // L4.4 (crux-summary-5): upstream split surface deps consumed by this unit for early cutoff.
    std::vector<SurfaceDependency> surface_deps;
    // L-OWN.8 (crux-summary-5): package-internal inferred receiver views (local summary only;
    // excluded from external `interface_surface_hash` / `SplitSurfaceHash`).
    std::vector<SummaryReceiverView> inferred_views;
};
struct SummaryFile {
    std::vector<UnitSummary> units;
};

// "crux-summary-5\n" (when any unit records `sdep`) or "crux-summary-4\n" (when none do), then
// "mac <hex64>\n" (and reads legacy "crux-summary-3\n"/"crux-summary-4\n") then per unit "unit
// <predict hex64> <input hex64> <source hex64> <count>\n", `count` lines "fn <index> <bits|->
// <start>:<end>|- <name bytes>:<name>\n" (bits = one 0/1 per parameter; start < end <=
// summary_offset_limit), then a4b's "dep <hex64>\n" lines (strictly ascending, at most
// summary_unit_limit), then L4.2's "fx <kind> <plen>:<primary> <mlen>:<member> <arg_count>
// [<alen>:<arg>...]\n" lines (bounded by summary_effect_* limits), then L4.4's "sdep <unit hex64>
// <mask 1..15> <replace 0|1> <decl hex64> <layout hex64> <borrow hex64> <inline hex64>\n" lines.
// MAC = keyed BLAKE3 of "crux-summary-mac-5\n" / "crux-summary-mac-4\n" + body after mac line.
std::string format_summaries(const Digest& secret, const SummaryFile& file);
// Early-cutoff verification & importer surface key calculation for L4.4 split surfaces.
bool surface_deps_satisfied(
    const UnitSummary& importer,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states);
Digest compute_importer_summary_key(const Digest& secret, std::string_view context,
                                    const Source& importer_source,
                                    const std::vector<SurfaceDependency>& deps);
// Nothing unless `bytes` is exactly a summary file MAC'd under `secret` (size <= max_bytes, MAC
// checked in constant time before parsing, strict grammar, bounds above, distinct predictions,
// distinct source keys, increasing function indices, bounded effects). Never throws on content.
std::optional<SummaryFile> parse_summaries(const Digest& secret, std::string_view bytes,
                                           size_t max_bytes);
// Strict checked parse/read variants throwing `SummaryStale` on any tampered, malformed,
// oversized, truncated, or unsupported summary input.
bool validate_recorded_effect(const RecordedEffect& effect);
SummaryFile parse_summaries_checked(const Digest& secret, std::string_view bytes, size_t max_bytes);
SummaryFile read_summaries_checked(const Digest& secret, const std::filesystem::path& file,
                                   const std::filesystem::path& size_file);
// Slice 2: the summary file is read before the sources load (its spans steer the lexer), so its
// read bound comes from a MAC'd size sidecar ("crux-summary-size-1 <bytes> <mac hex64>\n", MAC =
// keyed BLAKE3 of "crux-summary-size-mac-1\n<bytes>"), and the file must be exactly that size.
std::string format_summary_size(const Digest& secret, uint64_t size);
std::optional<uint64_t> parse_summary_size(const Digest& secret, std::string_view bytes);
std::optional<SummaryFile> read_summaries(const Digest& secret, const std::filesystem::path& file,
                                          const std::filesystem::path& size_file);
// The source key a unit's body spans are recorded under (stable across builds with one context).
Digest summary_source_key(const Digest& secret, std::string_view context, const Source& source);

// Thrown after the frontend when a used summary proves stale (input digest differs, or a skipped
// unit's CGU must be rebuilt): the driver reruns the build with summaries off.
struct SummaryStale final : std::exception {
    const char* what() const noexcept override {
        return "stale module summary";
    }
};

// L4.1 observations are per build. They never enter the wire format or decide eligibility.
enum class SummaryEffect {
    TypeInstance,
    Tuple,
    ResultShape,
    DynamicCall,
    GenericCall,
    Closure,
    AsyncOperation,
    AsyncPoll,
    OperationPoll,
    WriteInstance,
    Diagnostic,
    Registry,
    BorrowDiagnostic,
    Count
};
struct BodyEffects {
    std::bitset<static_cast<size_t>(SummaryEffect::Count)> kinds;
    SummaryEffect first = SummaryEffect::Count;
    void add(SummaryEffect kind) {
        if (kinds.none()) {
            first = kind;
        }
        kinds.set(static_cast<size_t>(kind));
    }
};
struct SummaryObservation {
    std::string_view lookup = "not_checked";
    std::string_view collection = "written";
    std::map<std::string_view, uint64_t> excluded;
    std::unordered_map<std::string, BodyEffects> functions;
    std::string first_function;
    SummaryEffect first = SummaryEffect::Count;
    // A borrow worker writes only its unit. Merge after the final pass, never from a failed try.
    std::vector<const Function*> borrow_reports;
    void record(const Function& function, BodyEffects effects);
};
struct SummaryReport {
    uint64_t units_tainted = 0;
    uint64_t fns_tainted = 0;
    std::string json;
    std::string explanation;
};

// Per-build summary state the checker and borrow checker consult (Program::body_summaries).
// Slice 2: as the loader's BodySkips, a unit whose source key has a summary lexes its recorded
// plain bodies as lazy placeholders. A lazy unit that then takes no summary parses them at
// enter_unit (no pass before a unit's bodies reads a plain free fn's body); one that fails to
// parse alone throws SummaryStale.
struct BodySummaries final : BodySkips {
    Digest secret{};
    std::string context; // check context folded into each prediction
    // Phase 3A: project-independent check context & hydrated summaries for `shipped_std` units.
    std::string std_context;
    std::unordered_map<std::string, const UnitSummary*> by_predict; // raw digest bytes
    std::unordered_map<std::string, const UnitSummary*> by_source;  // raw digest bytes
    std::unordered_map<std::string, const UnitSummary*> std_by_predict;
    std::unordered_map<std::string, const UnitSummary*> std_by_source;
    SummaryFile loaded;
    SummaryFile std_loaded;
    bool read = true; // false: record only (the retry after SummaryStale)
    bool trace = false;
    std::string_view miss = "prediction_miss";
    BodyEffects active_effects;                   // the checker processes plain bodies serially
    std::vector<SummaryObservation> observations; // empty unless tracing
    SummaryReport report(const Program& program, bool explain) const;
    // By unit index, sized at begin():
    std::vector<const UnitSummary*> used; // the summary a skipped unit took, else null
    std::vector<Digest> predict;          // the prediction computed before its bodies
    std::vector<Digest> std_predict;      // project-independent prediction for `shipped_std` units
    std::vector<uint8_t> used_std;        // 1 if unit took a hydrated global stdlib summary
    std::vector<uint8_t> tainted;         // a plain body reported or had an effect
    std::size_t current = 0;              // unit whose bodies run (checker run())
    uint64_t skipped_units = 0;
    uint64_t std_skipped_units = 0;
    // P2 a4b: the predictions (raw bytes) of the units that took a summary so far.
    std::unordered_set<std::string> taken;
    std::unordered_set<std::string> std_taken;
    uint64_t lazy_parsed = 0; // lazy bodies a non-skipped unit had to parse
    mutable std::unordered_map<const Source*, Digest> source_keys; // computed once per source
    mutable std::unordered_map<const Source*, Digest> std_source_keys;
    // P2 b3: the loader's prefetch workers ask skips() from several threads at once.
    mutable std::mutex source_keys_lock;
    BodySummaries() = default;
    BodySummaries(const BodySummaries&) = delete;
    BodySummaries& operator=(const BodySummaries&) = delete;
    ~BodySummaries() = default;
    // Optional L4.2 effect replay hook invoked per recorded effect when applying a unit summary.
    std::function<bool(const RecordedEffect&)> replay_effect;
    // Optional L4.4 upstream split surface + replace-bit snapshot keyed by raw unit_key bytes.
    std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> current_surface_states;
    std::unordered_map<std::string, size_t> unit_by_skey;
    uint64_t split_surface_cutoffs = 0;
    uint64_t split_surface_invalidations = 0;
    std::vector<std::vector<SurfaceDependency>> recorded_surface_deps;
    // L4.2 effect capture & replay state (serially mutated per plain body).
    std::vector<std::vector<RecordedEffect>> recorded;
    std::vector<std::unordered_set<std::string>> recorded_keys;
    std::vector<std::vector<std::shared_ptr<const InstanceCall>>> replayed_instance_calls;
    std::unordered_map<const Function*, std::vector<std::shared_ptr<const InstanceCall>>>
        replayed_fn_instance_calls;
    std::vector<RecordedEffect> pending_effects;
    std::string current_plain_fn;
    bool recording_plain = false;
    bool replaying_effects = false;
    bool capture_failed = false;
    uint32_t effect_scope_depth = 0;
    uint64_t scope_entry_reg = 0;
    uint64_t scope_reg_delta = 0;
    bool commit_pending_effects(std::size_t index);
    // After `loaded` (and optional `std_loaded`) is read (before the load): the lookup tables.
    void index();
    void begin(const Program& program);
    std::vector<Span> skips(const Source& source) const override;
    void forget(const Source& source) const override;
    void clear_source_keys() const;
    const Digest& source_key(const Source& source) const;
    const Digest& std_source_key(const Source& source) const;
    // Before unit `index`'s bodies: computes its prediction and takes a matching summary, or
    // parses the unit's lazy bodies.
    void enter_unit(Program& program, std::size_t index);
    bool skips(std::size_t unit) const {
        return unit < used.size() && used[unit] != nullptr;
    }

  private:
    void take_summary(Program& program, std::size_t index);
};
// Applies the skipped units' recorded replacement bits (before the borrow check's fixpoint).
void apply_summary_bits(Program& program);
// L4.4 / L-OWN.8: verifies after check_borrows that skipped units' consumed split surfaces and
// package-internal inferred receiver views still match non-skipped upstream units (else
// SummaryStale).
void verify_post_borrow_surfaces(const Program& program);
// P2 a4b (D-P2.32): what O2 per-module CGUs copied this build (Partition::cross_unit_inline):
// the copied functions (left out of their unit's summary, so always checked) and per unit the
// other units its CGUs copied from (recorded as deps).
struct SummaryCopies {
    std::vector<const Function*> copied;   // ascending, distinct
    std::vector<std::vector<size_t>> deps; // by unit index, ascending
    [[nodiscard]] bool has(const Function* f) const;
};
// From each CGU's referenced other-unit functions (IrCounts::cross_unit_callees or its copy
// record; nothing = unknown, which only a non-copying build has).
SummaryCopies summary_copies(const Program& program, const Partition& cgus,
                             const std::vector<std::optional<std::vector<std::string>>>& callees);
// The summary file this build writes: every unit no plain body tainted, with `inputs` (by unit
// index) as each one's input digest.
SummaryFile collect_summaries(const Program& program, const std::vector<std::string>& inputs,
                              const SummaryCopies* copies = nullptr);
} // namespace crux
