#pragma once

// The language server: inbox, documents, diagnostics, requests and dispatch.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "ImportInsertion.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Transport.hpp"
#include "lsp/Worker.hpp"
#include "protocol/Json.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
class Server
{
    Inbox& m_Inbox;
    struct Pending
    {
        Agni::Protocol::Json m_Message;
        std::string m_Error;
        bool m_Eof = false;
        std::string m_Fatal;
        size_t m_Cost = 0; // charge returned to the inbox once dispatched
    };
    std::deque<Pending> m_Pending;
    std::unordered_set<std::string> m_Cancelled;
    std::deque<std::string> m_CancelledOrder;
    std::map<std::string, Document> m_Documents; // by normalized path key
    mutable std::mutex m_ManualLock;             // manual_uris (D264 links, hover)
    // By parent directory: the link and when it was looked up (D366 lifetime
    // without watchers).
    mutable std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>> m_ManualUris;
    mutable int64_t m_ManualLookups = 0; // manual_directory_uri walks (agni/stats; manual_lock)
    const TargetDescription* m_Target = &HostTarget();
    bool m_TestBuild = true;
    std::optional<LanguageMode> m_LanguageModeOverride;
    bool m_Utf8 = false, m_Initialized = false, m_ShuttingDown = false;
    std::optional<int> m_ExitCode;
    // `agni/stats` (D216): deterministic work counters, answered only when the
    // client set initializationOptions `agni.testing: true`.
    bool m_Testing = false;
    bool m_Snippets = false;   // client completionItem.snippetSupport: call snippets
    bool m_WatchFiles = false; // client can register workspace/didChangeWatchedFiles watchers
    struct Stats
    {
        int64_t m_FinishedAnalyses = 0; // finished (not cancelled) document analyses
        // Of those that produced an analysis (D244): loaded and checked every unit
        // / rechecked the root of an earlier one (D241), and the units the rechecks
        // checked.
        int64_t m_FullAnalyses = 0, m_IncrementalAnalyses = 0, m_UnitsRechecked = 0;
        std::map<std::string, int64_t> m_Fallbacks; // why an offered base was not reused
        // Composite type name bytes the worker's interning table held after the
        // latest finished document analysis (testing: bounded across rechecks, no
        // full check between).
        int64_t m_InternedTypeNameBytes = 0;
        int64_t m_AnalysesStarted = 0;    // document analyses handed to the worker
        int64_t m_CancelledAnalyses = 0;  // superseded or preempted jobs that stopped early
        int64_t m_SupersededAnalyses = 0; // finished jobs whose document generation advanced meanwhile
        int64_t m_PositionIndexes = 0;    // interval indexes built for resolve_at
        int64_t m_HintReferences = 0;     // references an inlay hint request looked at (D367)
        int64_t m_TruncatedResponses = 0;
        int64_t m_ProbeAnalyses = 0;                     // completion re-analyses with the probe identifier (D207)
        int64_t m_ProbeHits = 0;                         // completions whose probe the checker recorded
        int64_t m_ProbeRechecks = 0;                     // probes that rechecked the previous probe's root (D256)
        int64_t m_ProbeBodyRechecks = 0;                 // of those, rechecks that skipped other bodies (D270)
        int64_t m_ProbeDiskTrusted = 0;                  // of those, rechecks that skipped disk revalidation (D272)
        std::map<std::string, int64_t> m_ProbeFallbacks; // why an offered probe base was not reused
        // Idle prewarms (D341): submitted, installed as the probe base, cancelled.
        int64_t m_Prewarms = 0, m_PrewarmsKept = 0, m_PrewarmsCancelled = 0;
        // Workspace index (R3c.3): finished / cancelled builds, and of the latest
        // finished one the programs built and files indexed.
        int64_t m_WorkspaceBuilds = 0, m_CancelledWorkspaceBuilds = 0;
        // Run-loop turns a due workspace build waited for a backed-off prewarm
        // (D345).
        int64_t m_WorkspaceHolds = 0;
        int64_t m_WorkspaceRebuilt = 0;
        int64_t m_WorkspaceDiscoveryWorkers = 0;
        int64_t m_WorkspaceRootWorkers = 0;
        int64_t m_WorkspaceDependenciesReused = 0;
        int64_t m_DependenciesReused = 0;
        int64_t m_DependenciesStored = 0;
        int64_t m_WorkspaceMemoryHits = 0;
        int64_t m_WorkspaceDiskHits = 0;
        int64_t m_WorkspacePatched = 0;
        int64_t m_WorkspaceWrites = 0;
        int64_t m_WorkspacePrograms = 0, m_WorkspaceFiles = 0;
        std::map<std::string, int64_t> m_Requests; // served by method (table methods only)
    } m_Stats;

    // ----- inbox -----
    void RememberCancellation(const Agni::Protocol::Json& id);
    void Pull(bool wait, std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);
    auto TakeCancellation(const Agni::Protocol::Json& id) -> bool;
    auto ChangePending(const std::string& uri) const -> bool;
    // ----- documents -----
    auto Find(const Agni::Protocol::Json* params) -> Document*;
    auto OpenBytes() const -> size_t;
    void Invalidate(Document& document, bool ownChange);
    // `disk`: the file at `key` changed on disk (watched-file event); the
    // restaled documents' root recheck bases are retired too, since their
    // imports' stamps may predate the write.
    void MarkDependentsStale(const std::string& key, bool disk = false);
    void MarkAllStale();
    // Disk changed under every document (didSave, a non-source watched file): no
    // base survives, nor does any job submitted before now (disk_event_ticket).
    void ForgetBases();
    uint64_t m_DiskEventTicket = 0; // jobs with tickets up to this one read disk before an event
    void Refuse(Document& document, const std::string& reason);
    void CollectOverlays(Overlays& result) const;
    auto Refusal(const std::string& file) const -> const std::string*;
    auto Current(Document& document) -> Analysis*;
    auto ProjectRequest(Document& document, const Agni::Protocol::Json& params, NavigationKind kind)
        -> std::optional<Agni::Protocol::Json>;
    // ----- analysis worker (D212) -----
    // The one job the worker holds, as the main thread submitted it.
    struct InFlight
    {
        uint64_t m_Ticket = 0;
        std::string m_Key;         // its document
        uint64_t m_Generation = 0; // the document's generation at submission
        bool m_Probing = false;    // a completion / signature probe for the request being served
        bool m_Background = false; // a dependent restaled by another document, not an own edit
        std::shared_ptr<std::atomic<bool>> m_Cancel;
        bool m_Workspace = false; // a workspace build; `generation` = workspace_generation then
        bool m_Prewarm = false;   // an idle prewarm probe (D341); `probing` is set too
    };
    std::optional<InFlight> m_InFlight;
    uint64_t m_Tickets = 0, m_Generations = 0;
    const Agni::Protocol::Json* m_Serving = nullptr; // id of the request being answered: its waits can be cancelled
    // The served request was cancelled while it waited; Request() answers
    // RequestCancelled.
    bool m_Interrupted = false;
    auto JobFor(const Document& document, std::shared_ptr<const std::string> text, bool probing) -> AnalysisJob;
    void Submit(Document& document);
    auto RunningFor(const Document& document) const -> bool;
    auto Collect() -> std::optional<AnalysisDone>;
    auto Await(uint64_t ticket) -> std::shared_ptr<Analysis>;
    void MakeRoom(const Document& document);
    // `focus`: the cursor byte offset in `text` (where the caller put the probe
    // identifier, or the callee for signature help), never searched for: user
    // text may spell the identifier.
    auto Probe(const Document& document, std::string text, size_t focus) -> std::shared_ptr<Analysis>;
    auto NextStale(std::chrono::steady_clock::time_point now,
                   std::optional<std::chrono::steady_clock::time_point>& deadline) -> Document*;
    // Idle prewarm (C bench 6, D341): with nothing else to run, the active
    // document (the last one opened or edited) gets one background probe of its
    // current text, so its first completion rechecks a probe base instead of
    // loading the program. Cancelled by any invalidation and by a request needing
    // the worker (make_room); at most one document holds a prewarmed base. On
    // unless agni.testing, then only with agni.prewarm: true. D342: closing the
    // active document hands the role to the open document active most recently; a
    // request for the prewarming document awaits the prewarm (it becomes the
    // request's base); a request for another document cancels it and backs the
    // next prewarm off (prewarm_backoff, doubling per request cancel up to
    // max_prewarm_backoff, reset when a prewarm is kept), so a stream of requests
    // does not restart a full probe each idle gap. D345: a due background
    // workspace build waits out that backoff too (the same requests would cancel
    // it), then runs after the prewarm; `backed_off` reports the wait. A request
    // cancelling a background workspace build backs the next build off the same
    // way.
    bool m_Prewarm = true;
    size_t m_SemanticTokenCap = k_MaxSemanticTokens; // lower only under agni.testing (D343)
    std::string m_ActiveKey;
    uint64_t m_Activity = 0;                // the last Document::active_tick handed out
    std::weak_ptr<Analysis> m_Prewarmed;    // the prewarm base installed last
    std::vector<std::string> m_PrewarmKeys; // the open documents the running prewarm read (D272)
    std::chrono::milliseconds m_PrewarmBackoff{0};
    std::chrono::steady_clock::time_point m_PrewarmAfter;
    static constexpr std::chrono::milliseconds k_MinPrewarmBackoff{250};
    static constexpr std::chrono::milliseconds k_MaxPrewarmBackoff{8000};
    auto SubmitPrewarm(std::chrono::steady_clock::time_point now,
                       std::optional<std::chrono::steady_clock::time_point>& deadline, bool& backedOff) -> bool;
    // ----- workspace index (R3c.3, D245-D249) -----
    std::vector<Fs::path> m_Folders; // normalized workspace folders, at most max_workspace_folders
    std::shared_ptr<const WorkspaceIndex> m_Catalog;
    std::shared_ptr<const WorkspaceIndex> m_Workspace; // latest finished build
    // Bumped by every change a build reads (document text, disk events, target,
    // folders); a build serves only its own generation with the open versions it
    // read (D246).
    uint64_t m_WorkspaceGeneration = 1;
    uint64_t m_WorkspaceFailed = 0; // the generation whose build failed (not retried)
    std::chrono::steady_clock::time_point m_WorkspaceReadyAt;
    // D345: a request cancelling a background build pushes the next one back
    // (same doubling as the prewarm's, reset when a build finishes), so a request
    // stream does not restart it.
    std::chrono::milliseconds m_WorkspaceBackoff{0};
    void WorkspaceChanged();
    auto CatalogFresh() const -> bool;
    auto CurrentVersions(const WorkspaceIndex& index) const -> bool;
    auto WorkspaceFresh(const std::optional<RenameScope>& rename = std::nullopt) const -> bool;
    void SubmitWorkspace(bool background, const std::optional<RenameScope>& rename = std::nullopt,
                         bool catalog = false);
    auto CurrentWorkspace(const std::optional<RenameScope>& rename = std::nullopt, bool catalog = false)
        -> std::shared_ptr<const WorkspaceIndex>;
    auto WorkspaceDue(std::chrono::steady_clock::time_point now,
                      std::optional<std::chrono::steady_clock::time_point>& deadline) const -> bool;
    void SetFolders(const Agni::Protocol::Json& params);
    void DidChangeWorkspaceFolders(const Agni::Protocol::Json& params);
    // One site of a declaration: file key, path, identifier bytes and the text
    // they index.
    struct Site
    {
        std::string m_Key, m_Path;
        Span m_Span;
        const std::string* m_Text = nullptr;
    };
    auto DeclarationSites(const Analysis& analysis, const SymbolReference& found, bool includeDeclaration,
                          const WorkspaceIndex* index) const -> std::vector<Site>;
    auto References(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // IS1 C3: a requirement (`found` = a bound call / its declaration, or the
    // requirement name under `offset` when nothing resolved) -> the requirement
    // first, then every `fn T.m` meeting it; empty when the cursor names no
    // requirement.
    auto RequirementSites(const Analysis& analysis, size_t offset, const SymbolReference* found) const
        -> std::vector<Location>;
    // ----- rename (R3c.4, D214, D250) -----
    // Set by a handler that refuses: request() answers this error instead of the
    // result.
    std::optional<std::pair<int, std::string>> m_Failure;
    // What a rename at a position changes: the declaration (or, through an `as`
    // alias, only the alias binding: `alias`), spelled `name` at the cursor's
    // site.
    struct RenameTarget
    {
        std::shared_ptr<Analysis> m_Analysis;
        SymbolReference m_Found;
        std::string m_Name;
        bool m_Alias = false;
    };
    auto FindRenameTarget(Document& document, const Agni::Protocol::Json& params) -> std::optional<RenameTarget>;
    auto Editable(const std::string& key) const -> bool;
    auto CallIndex(Document& document, const Agni::Protocol::Json& params) -> std::shared_ptr<const WorkspaceIndex>;
    auto CallRename(Document& document, const Agni::Protocol::Json& params, const std::string* replacement)
        -> std::optional<Agni::Protocol::Json>;
    auto RenameEdits(const std::vector<Site>& sites, const std::function<std::string(const Site&)>& replacement)
        -> Agni::Protocol::Json;
    auto PrepareRename(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto Rename(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto DocumentHighlight(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto LoanRegion(const Analysis& analysis, size_t offset, const LineIndex& lines)
        -> std::optional<Agni::Protocol::Json>;
    auto WorkspaceSymbols(const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // ----- diagnostics -----
    auto UnitText(const Analysis& analysis, const std::string& file) const -> const std::string*;
    using LocationLines = std::map<std::string, LineIndex>;
    auto LocationJson(const Analysis& analysis, const Location& where, LocationLines* indices = nullptr) const
        -> Agni::Protocol::Json;
    auto ForeignAnchor(const Analysis& analysis, const std::string& file) const -> Span;
    auto Diagnostics(const Analysis& analysis) const -> Agni::Protocol::Json;
    auto ManualUri(const std::string& file) const -> std::string;
    void ForgetManualUris(); // a watched-file event: docs/manual may have come
                             // or gone (D357)
    auto DiagnosticHover(Analysis& analysis, size_t offset) const -> std::optional<std::pair<Span, std::string>>;
    void Publish(Document& document);
    void PublishRefused(Document& document) const;
    // ----- notifications -----
    void DidOpen(const Agni::Protocol::Json& params);
    void DidChange(const Agni::Protocol::Json& params);
    void DidClose(const Agni::Protocol::Json& params);
    void DidChangeConfiguration(const Agni::Protocol::Json& params);
    void DidChangeWatchedFiles(const Agni::Protocol::Json& params);
    void RegisterWatchers() const;
    // ----- requests -----
    auto Initialize(const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    static auto Symbol(const std::string& name, int kind, const std::string& detail, const LineIndex& lines, Span range,
                       Span selection, bool utf8Positions) -> Agni::Protocol::Json;
    auto DocumentSymbols(Document& document) const -> Agni::Protocol::Json;
    void IndexPositions(Analysis& analysis);
    auto ResolveAt(Analysis& analysis, size_t offset) -> std::optional<SymbolReference>;
    auto NewSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>;
    auto LiteralSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>;
    auto GenericSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>;
    auto LayoutSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>;
    // Builtin type (`i32`, `char`, `never`, the `*` of `T*`) or keyword
    // (`unsafe`, `&raw`) under the cursor: one short doc from
    // features_builtins.cpp's table + a manual link.
    auto BuiltinSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>;
    auto Hover(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto Definition(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto TypeDefinition(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto Formatted(const Document& document) -> std::optional<std::string>;
    auto Formatting(const Document& document) -> Agni::Protocol::Json;
    static auto SplitLines(const std::string& text) -> std::vector<std::string>;
    auto RangeFormatting(const Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    static auto LineStart(const std::string& text, size_t offset) -> size_t;
    static auto LineRest(const std::string& text, size_t offset) -> size_t;
    auto Completion(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto SignatureHelp(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto FoldingRanges(Document& document) -> Agni::Protocol::Json; // counts + announces its own truncation
    auto SelectionRanges(Document& document, const Agni::Protocol::Json& params) const -> Agni::Protocol::Json;
    // ----- semantic tokens (R3c.5, D220, D251) -----
    uint64_t m_TokenResults = 0; // resultIds handed out
    static auto SemanticTokensLegend() -> Agni::Protocol::Json;
    auto SemanticData(Document& document, size_t from, size_t to) -> std::optional<std::vector<uint32_t>>;
    auto SemanticTokensFull(Document& document) -> Agni::Protocol::Json;
    auto SemanticTokensDelta(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto SemanticTokensRange(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // ----- inlay hints (R3c.5 slice 2, D221, D252) -----
    struct HintSettings
    {
        bool m_BindingTypes = true, m_ParameterNames = true, m_BorrowSources = true, m_Moves = true;
    } m_HintSettings;
    bool m_HintRefresh = false;      // client workspace.inlayHint.refreshSupport
    bool m_CodeDescriptions = false; // client publishDiagnostics.codeDescriptionSupport (D344)
    bool m_OriginLocations = false;  // client publishDiagnostics.relatedInformation
    bool m_DocumentChanges = false;  // client workspaceEdit.documentChanges, else rename `changes`
    bool m_ApplyEdit = false;        // client workspace.applyEdit support
    uint64_t m_HintRefreshes = 0;    // workspace/inlayHint/refresh requests sent (their ids)
    uint64_t m_ApplyEditIds = 0;     // workspace/applyEdit requests sent (their ids)
    // Applies the hint switches the settings name; true when one changed.
    auto ApplyHintSettings(const Agni::Protocol::Json* settings) -> bool;
    auto InlayHints(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // ----- code actions (R3c.6, D215, D253) -----
    auto CodeActions(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // ----- call hierarchy (R3c.6, D254) -----
    auto PrepareCallHierarchy(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto CallHierarchy(const Agni::Protocol::Json& params, bool incoming) -> Agni::Protocol::Json;
    // ----- type hierarchy -----
    auto PrepareTypeHierarchy(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    auto TypeHierarchy(const Agni::Protocol::Json& params, bool supertypes) -> Agni::Protocol::Json;
    // ----- code lens -----
    auto CodeLens(Document& document) -> Agni::Protocol::Json;
    // ----- execute command / refactors -----
    auto ExecuteCommand(const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    void EmitEnterpriseRefactorActions(Document& document, const Analysis& analysis, size_t from, size_t to,
                                       const std::vector<std::string>& onlyKinds, Agni::Protocol::Json& actions);
    auto StatsResult(const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // agni/dumpAnalysis (testing only, D244): the document's analysis as
    // comparable state; with `full`, a fresh full analysis of its current text
    // that is never installed.
    auto DumpAnalysis(Document& document, const Agni::Protocol::Json& params) -> Agni::Protocol::Json;
    // ----- dispatch -----
    struct RequestSpec;
    static auto RequestTable() -> const std::vector<RequestSpec>&;
    auto Capped(const RequestSpec& spec, Agni::Protocol::Json result) -> Agni::Protocol::Json;
    void Request(const Agni::Protocol::Json& id, const std::string& method, const Agni::Protocol::Json& params);
    void Notify(const std::string& method, const Agni::Protocol::Json& params);
    void Dispatch(Pending& item);

    // Last member: destroyed first, so the worker stops before anything it
    // reports to.
    AnalysisWorker m_Worker{[this]
                            {
                                m_Inbox.Wake();
                            }};

public:
    explicit Server(Inbox& source, std::optional<LanguageMode> languageModeOverride = std::nullopt)
        : m_Inbox(source), m_LanguageModeOverride(languageModeOverride)
    {
    }
    auto Run() -> int;
};
struct CalleeTarget
{
    const Unit* m_Owner = nullptr;
    const Function* m_Function = nullptr;
    Span m_Declaration; // the callee's name in its own unit's text
};
// The function a resolved reference declares (signature help, inlay hints).
auto FunctionAt(const Program& program, const SymbolReference& reference) -> std::optional<CalleeTarget>;
// R4c c1 (D559): the generic parameters a module declares (fn / struct / enum /
// alias), each with its owner's name. A fn's parameters are checked (c3, D468):
// `scope_end` = its body's end, and `generic_uses` finds the parameter's uses
// in its signature and body by token. A generic struct / enum's parameters are
// checked too (c5, D471): `scope_end` = the declaration's closing
// `}` (found by token); a generic alias's (c5 slice 2, D474) = its `;`. Const
// params are checked only on structs / enums (c5 slice 7, D484;
// `const_checked`), elsewhere still E0901.
struct GenericSite
{
    const GenericParam* m_Param;
    std::string_view m_Owner;
    size_t m_ScopeEnd = 0;
    bool m_ConstChecked = false;
};
auto GenericSites(const Module& module, const std::vector<Token>& tokens) -> std::vector<GenericSite>;
auto GenericUses(const std::vector<Token>& tokens, const GenericSite& site) -> std::vector<Span>;
// Where an added `import` line goes (code actions, auto-import completion;
// D253): after the last import line, else after the `module` line, else at the
// very top.
auto FindImportInsertion(const std::string& text, const std::vector<std::pair<std::string, Span>>& imports)
    -> ImportInsertion;
// The import path of a workspace module (its display name; another package's
// entry module by the package name alone), or nullopt when only an internal
// label spells it.
auto ImportModulePath(const std::string& module, bool packageEntry) -> std::optional<std::string>;
} // namespace Agni::Lsp
