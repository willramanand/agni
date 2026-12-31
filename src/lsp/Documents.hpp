#pragma once

// Documents and analysis.
#include "analysis/ResolutionIndex.hpp"
#include "AnalysisSession.hpp"
#include "borrow/Facts.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "model/LanguageMode.hpp"
#include "model/Program.hpp"
#include "modules/SourceProvider.hpp"
#include "protocol/Json.hpp"
#include "source/PackagePlan.hpp"
#include "source/PackageSpelling.hpp"
#include "syntax/Layout.hpp"

namespace Agni::Lsp
{
// Every open document's text as an immutable snapshot (D212): an analysis on
// the worker reads these while the main thread goes on editing the documents
// themselves.
class Overlays final : public SourceProvider
{
public:
    std::map<std::string, std::shared_ptr<const std::string>> m_Texts;
    [[nodiscard]]
    auto Text(const Fs::path& path) const -> const std::string* override;
    [[nodiscard]]
    auto TextByKey(const std::string& key) const -> const std::string*
    {
        const auto k_Found = m_Texts.find(key);
        return k_Found == m_Texts.end() ? nullptr : k_Found->second.get();
    }
};
struct HintIndex; // features_hints.cpp
struct InlayHintItem
{
    size_t m_Offset = 0;
    std::string m_Label;
    int m_Kind = 1; // 1 = Type, 2 = Parameter, 0 = none (a custom hint)
    bool m_PadLeft = false, m_PadRight = false;
    std::string m_Tooltip;
    // Made from borrow-check facts (`moved`, inferred `from p`), not from
    // bindings / parameters: the hints a syntax error drops and the last-good
    // memo keeps (D375).
    bool m_Borrow = false;
};
// Last-good inlay hints of one root-unit function (D375): its text and hints
// (offsets relative to its start) from syntax-clean analyses that answered hint
// requests over it. Only [covered_from, covered_to] (relative, inclusive) was
// asked for: ranges are never widened (D367 keeps a request to the references
// near it).
struct HintMemo
{
    std::string m_Text;
    size_t m_CoveredFrom = 0, m_CoveredTo = 0;
    std::vector<InlayHintItem> m_Hints;
};
// A certificate for a single source file in a successfully checked program.
// Only the digest and old body locations go into the workspace record.
struct BodyLayout
{
    std::string m_Shape;
    std::vector<Span> m_Bodies;
    size_t m_Size = 0;
};
auto DescribeBodies(const Unit& unit) -> BodyLayout;

struct Analysis
{
    BodyLayout m_Bodies;
    std::optional<ProjectNavigation> m_Navigation;
    int64_t m_Version = 0;
    uint64_t m_Generation = 0;
    std::unique_ptr<Source> m_Source;
    std::optional<Program> m_Program;
    ResolutionIndex m_Index;
    // Move / loan facts of the full borrow check (R3d.6, D282); empty for a probe
    // or a file the check never reached. Facts of other units carry their own
    // `source`: filter by it.
    BorrowFacts m_Facts;
    SyntaxLayout m_Layout;
    std::vector<Span> m_Inactive;
    std::vector<std::pair<std::string, Span>> m_Imports;
    // Own imports by the name they bind (`import std::memory;`: memory ->
    // std.memory).
    std::map<std::string, std::string, std::less<>> m_ImportAliases;
    std::set<std::string> m_Inputs;
    bool m_DependsOnEverything = true;
    bool m_OutsideRoots = false; // ProjectContext::outside_roots
    std::string m_ContextNote;
    // How this analysis's plan spells packages (D237); null for a standalone
    // file. Requests and publishing bind it, so a later analysis of another
    // document never respells this one.
    std::shared_ptr<const PackageSpellings> m_Spellings;
    std::string m_Target;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    bool m_Complete = false;     // every stage ran; otherwise checking stopped at the first error
    bool m_SyntaxFailed = false; // the own text had parse errors: never borrow-checked (D227)
    // Position lookups (resolve_at): built on first use, then reused for this
    // analysis.
    std::optional<IntervalIndex> m_ReferenceSpans, m_TypePathSpans;
    // Own-file diagnostics with an explanation, by span (hover, D344); ids index
    // source->diagnostics.
    std::optional<IntervalIndex> m_ExplainedSpans;
    // Inlay hint lookup (D367): own-file references by end, call spans; built on
    // first use.
    std::shared_ptr<const HintIndex> m_HintIndex;
    // Root recheck (history.md#editor-tooling-r3 R3c.2, D241-D244).
    // `incremental`: this analysis rechecked units[0] of an earlier one's program
    // (`units_checked` = 1) instead of loading and checking every unit;
    // `fallback`: why an offered earlier analysis was not reused. `reusable`:
    // `program` may serve the next edit's recheck. Only the worker touches these
    // and `program` once the document's version moved past `version`.
    bool m_Incremental = false;
    size_t m_UnitsChecked = 0;
    size_t m_DependenciesReused = 0;
    size_t m_DependenciesStored = 0;
    std::string m_Fallback;
    bool m_Reusable = false;
    std::vector<UnitOrigin> m_Origins;
    std::string m_PlanIdentity;
    std::string m_Project; // the project context the program was loaded under
                           // (root + plan)
    // Probe bases (D272): the ticket of the job that last checked `program`'s
    // disk view (loaded it, or revalidated it in base_blocker) and the
    // open-document paths it saw then. Set by the main thread when the probe
    // returns.
    uint64_t m_DiskChecked = 0;
    std::vector<std::string> m_OverlayKeys;
    // Bytes of composite type names the worker thread's interning table held when
    // this analysis finished (agni/stats, testing): a recheck must not let it
    // grow edit after edit.
    size_t m_InternedTypeNameBytes = 0;
};
struct Document
{
    std::string m_Uri, m_Key;
    Fs::path m_Path;
    std::string m_Text;
    int64_t m_Version = 0;
    std::string m_Refused; // non-empty: features disabled for this document state
    std::shared_ptr<Analysis> m_Analysis;
    // The latest finished analysis of this document's own text (installed or
    // superseded), the next edit's root recheck base (D241). Once a job takes it,
    // only the worker reads its program: requests use `analysis` only at the
    // document's current version.
    std::shared_ptr<Analysis> m_Base;
    // The completion / signature probes' own recheck base (R3c.7, D256): the
    // latest reusable probe analysis. Never `base` or `analysis` (a probe
    // consumes its base's program), and offered to the next probe only while
    // nothing else holds it.
    std::shared_ptr<Analysis> m_ProbeBase;
    int64_t m_PrewarmedVersion = -1; // the version an idle prewarm last ran for (D341)
    uint64_t m_ActiveTick = 0;       // when it last became the active document (D342)
    // Outline of the last text that parsed; answers documentSymbol while the
    // current text has no syntax tree (D227).
    std::optional<Agni::Protocol::Json> m_Symbols;
    // Inlay hints per function ("fn name" / "method name") while a syntax error
    // hides the borrow facts (D375, history.md#editor-r3d "Last-good inlay
    // hints").
    std::unordered_map<std::string, HintMemo> m_HintMemo;
    // Semantic tokens (R3c.5, D251): the last stream answered and its resultId,
    // the base of the next full/delta request. One per document; an id the client
    // sends is only compared.
    std::string m_TokensId;
    std::vector<uint32_t> m_Tokens;
    int64_t m_TokensCutNoted = -1; // the version whose token cut was announced (D368)
    bool m_Stale = true;
    std::optional<int64_t> m_Published;
    // Scheduling (D212). `generation` counts invalidations, so a finished
    // analysis knows whether its document went stale while it ran. Own edits are
    // `urgent` (no debounce); a document made stale by another one waits until
    // `ready_at` (background dependents).
    uint64_t m_Generation = 0;
    bool m_Urgent = true;
    std::chrono::steady_clock::time_point m_ReadyAt;
    // Immutable copy of `text` handed to analyses; dropped on every text change
    // and made again on first use.
    auto SharedText() const -> const std::shared_ptr<const std::string>&
    {
        if (!m_TextSnapshot)
        {
            m_TextSnapshot = std::make_shared<const std::string>(m_Text);
        }
        return m_TextSnapshot;
    }
    void TextChanged()
    {
        m_TextSnapshot.reset();
    }

private:
    mutable std::shared_ptr<const std::string> m_TextSnapshot;
};
// Cancellable test hold at the start of an analysis or probe of `path`.
void StallForTests(const Fs::path& path, bool probing = false);
auto AnalysisHolds() -> int64_t; // test holds begun inside a root recheck so far (agni/stats)
// `name` spells a builtin type (i32, bool, void, ...). Uses the checker's own
// builtin list: the interner pre-seeds the builtin spellings as
// SymbolIds 1..kBuiltinSymbolCount. (Every short name interns, so two TypeNames
// sharing an id says nothing about builtin-ness.)
inline auto IsBuiltinTypeName(const std::string& name) -> bool
{
    const auto k_Id = TypeName(name).SymbolId();
    return k_Id && *k_Id != k_EmptySymbolId && *k_Id <= k_BuiltinSymbolCount;
}
// One analysis of `text` (the document at `path`, `version`). `probing`: the
// text holds the completion probe; checking records it (D207). Runs on the
// analysis worker (D212): reads only its arguments, and stops via
// ThreadBailKind::kCancelled when the thread's cancellation flag is set. `base`: the
// document's latest earlier analysis (an older version, never read by the main
// thread again), whose program a root recheck takes over when the rules allow
// (D241); an interrupted recheck leaves it reusable. `focus`: a probe's cursor
// byte offset; a probe recheck then checks only the root function body holding
// it (D270). `trust_disk`: the base's disk view is known current (D272,
// base_blocker).
auto Analyze(const Fs::path& path, const std::string& text, int64_t version, const SourceProvider& overlays,
             const TargetDescription& target, bool probing = false, const std::shared_ptr<Analysis>& base = nullptr,
             std::optional<size_t> focus = std::nullopt, bool trustDisk = false, bool testBuild = true,
             std::optional<LanguageMode> languageModeOverride = std::nullopt) -> std::shared_ptr<Analysis>;
} // namespace Agni::Lsp
