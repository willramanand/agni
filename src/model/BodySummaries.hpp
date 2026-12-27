#pragma once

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
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;

// Empty if the body can be reused, otherwise the reason to check it again.
auto SummaryExclusion(const Function& f) -> std::string_view;

// A function whose body a summary may skip: not generic (instances clone
// checked bodies), not a const fn (constants run it), not async / gen (the
// frame transform needs it), no closure, and not shaped like an inline
// projection (importers inline its checked body, D787).
auto SummaryPlainFunction(const Function& f) -> bool;

struct SummaryObservation
{
    std::string_view m_Lookup = "not_checked";
    std::string_view m_Collection = "written";
    std::map<std::string_view, uint64_t> m_Excluded;
    std::unordered_map<std::string, BodyEffects> m_Functions;
    std::string m_FirstFunction;
    SummaryEffect m_First = SummaryEffect::Count;
    // A borrow worker writes only its unit. Merge after the final pass, never
    // from a failed try.
    std::vector<const Function*> m_BorrowReports;
    void Record(const Function& function, BodyEffects effects);
};
struct SummaryReport
{
    uint64_t m_UnitsTainted = 0;
    uint64_t m_FnsTainted = 0;
    std::string m_Json;
    std::string m_Explanation;
};

// Per-build summary state the checker and borrow checker consult
// (Program::body_summaries). Slice 2: as the loader's BodySkips, a unit whose
// source key has a summary lexes its recorded plain bodies as lazy
// placeholders. A lazy unit that then takes no summary parses them at
// EnterUnit (no pass before a unit's bodies reads a plain free fn's body); one
// that fails to parse alone returns SummaryStale.
struct BodySummaries final : BodySkips
{
    Digest m_Secret{};
    std::string m_Context; // check context folded into each prediction
    // Phase 3A: project-independent check context & hydrated summaries for
    // `shipped_std` units.
    std::string m_StdContext;
    std::unordered_map<std::string, const UnitSummary*> m_ByPredict; // raw digest bytes
    std::unordered_map<std::string, const UnitSummary*> m_BySource;  // raw digest bytes
    std::unordered_map<std::string, const UnitSummary*> m_StdByPredict;
    std::unordered_map<std::string, const UnitSummary*> m_StdBySource;
    SummaryFile m_Loaded;
    SummaryFile m_StdLoaded;
    bool m_Read = true; // false: record only (the retry after SummaryStale)
    bool m_Stale = false;
    bool m_Trace = false;
    std::string_view m_Miss = "prediction_miss";
    BodyEffects m_ActiveEffects;                    // the checker processes plain bodies serially
    std::vector<SummaryObservation> m_Observations; // empty unless tracing
    auto Report(const Program& program, bool explain) const -> SummaryReport;
    // By unit index, sized at Begin():
    std::vector<const UnitSummary*> m_Used; // the summary a skipped unit took, else null
    std::vector<Digest> m_Predict;          // the prediction computed before its bodies
    std::vector<Digest> m_StdPredict;       // project-independent prediction for `shipped_std` units
    std::vector<uint8_t> m_UsedStd;         // 1 if unit took a hydrated global stdlib summary
    std::vector<uint8_t> m_Tainted;         // a plain body reported or had an effect
    std::size_t m_Current = 0;              // unit whose bodies run (checker run())
    uint64_t m_SkippedUnits = 0;
    uint64_t m_StdSkippedUnits = 0;
    // P2 a4b: the predictions (raw bytes) of the units that took a summary so
    // far.
    std::unordered_set<std::string> m_Taken;
    std::unordered_set<std::string> m_StdTaken;
    uint64_t m_LazyParsed = 0;                                      // lazy bodies a non-skipped unit had to parse
    mutable std::unordered_map<const Source*, Digest> m_SourceKeys; // computed once per source
    mutable std::unordered_map<const Source*, Digest> m_StdSourceKeys;
    // P2 b3: the loader's prefetch workers ask SkippedBodies() from several
    // threads at once.
    mutable std::mutex m_SourceKeysLock;
    BodySummaries() = default;
    BodySummaries(const BodySummaries&) = delete;
    auto operator=(const BodySummaries&) -> BodySummaries& = delete;
    ~BodySummaries() override = default;
    // Optional L4.2 effect replay hook invoked per recorded effect when applying
    // a unit summary.
    std::function<bool(const RecordedEffect&)> m_ReplayEffect;
    // Optional P03 deferred function-level reuse hook invoked once m_ReplayEffect
    // is bound in CheckBodies, adopting reusable functions that have recorded effects.
    std::function<void()> m_AdoptDeferredFnReuse;
    // Optional L4.4 upstream split surface + replace-bit snapshot keyed by raw
    // unit_key bytes.
    std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> m_CurrentSurfaceStates;
    std::unordered_map<std::string, size_t> m_UnitBySkey;
    uint64_t m_SplitSurfaceCutoffs = 0;
    uint64_t m_SplitSurfaceInvalidations = 0;
    std::vector<std::vector<SurfaceDependency>> m_RecordedSurfaceDeps;
    // L4.2 effect capture & replay state (serially mutated per plain body).
    std::vector<std::vector<RecordedEffect>> m_Recorded;
    std::vector<std::unordered_set<std::string>> m_RecordedKeys;
    // P03: per-function effect capture and taint tracking for function-level reuse.
    std::unordered_map<std::string, std::vector<RecordedEffect>> m_RecordedByFn;
    std::unordered_set<std::string> m_TaintedFns;
    mutable std::mutex m_TaintedFnsLock;
    bool m_CapturePerFn = false;
    std::vector<std::vector<std::shared_ptr<const InstanceCall>>> m_ReplayedInstanceCalls;
    std::unordered_map<const Function*, std::vector<std::shared_ptr<const InstanceCall>>> m_ReplayedFnInstanceCalls;
    std::vector<RecordedEffect> m_PendingEffects;
    std::string m_CurrentPlainFn;
    bool m_RecordingPlain = false;
    bool m_ReplayingEffects = false;
    bool m_CaptureFailed = false;
    uint32_t m_EffectScopeDepth = 0;
    uint64_t m_ScopeEntryReg = 0;
    uint64_t m_ScopeRegDelta = 0;
    auto CommitPendingEffects(std::size_t index) -> bool;
    auto CommitPendingEffectsForFn(std::string_view fnLinkName) -> bool;
    void RecordFnTaint(std::string_view fnLinkName);
    // After `loaded` (and optional `std_loaded`) is read (before the load): the
    // lookup tables.
    void Index();
    void Begin(const Program& program);
    auto SkippedBodies(const Source& source) const -> std::vector<Span> override;
    void ForgetSource(const Source& source) const override;
    void ClearSourceKeys() const;
    auto SourceKey(const Source& source) const -> const Digest&;
    auto StdSourceKey(const Source& source) const -> const Digest&;
    // Before unit `index`'s bodies: computes its prediction and takes a matching
    // summary, or parses the unit's lazy bodies. Returns SummaryStale on stale or
    // invalid summary data.
    [[nodiscard]]
    auto EnterUnit(Program& program, std::size_t index, bool (&parseLazyBody)(Source&, Function&, LanguageMode))
        -> std::expected<void, SummaryStale>;
    auto Skips(std::size_t unit) const -> bool
    {
        return unit < m_Used.size() && m_Used[unit] != nullptr;
    }

private:
    [[nodiscard]]
    auto TakeSummary(Program& program, std::size_t index) -> std::expected<void, SummaryStale>;
};
// Applies the skipped units' recorded replacement bits (before the borrow
// check's fixpoint).
void ApplySummaryBits(Program& program);

} // namespace Agni
