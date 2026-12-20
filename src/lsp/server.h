#ifndef AGNI_SRC_LSP_SERVER_H_
#define AGNI_SRC_LSP_SERVER_H_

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

#include "analysis/resolution_index.h"
#include "import_insertion.hpp"
#include "lsp/documents.h"
#include "lsp/protocol.h"
#include "lsp/transport.h"
#include "lsp/worker.h"
#include "protocol/Json.hpp"
#include "syntax/token.h"

namespace crux::lsp {
class Server {
  Inbox& inbox_;
  struct Pending {
    Agni::Protocol::Json message;
    std::string error;
    bool eof = false;
    std::string fatal;
    size_t cost = 0;  // charge returned to the inbox once dispatched
  };
  std::deque<Pending> pending_;
  std::unordered_set<std::string> cancelled_;
  std::deque<std::string> cancelled_order_;
  std::map<std::string, Document> documents_;  // by normalized path key
  mutable std::mutex manual_lock_;  // manual_uris (D264 links, hover)
  // By parent directory: the link and when it was looked up (D366 lifetime
  // without watchers).
  mutable std::map<
      std::string,
      std::pair<std::string, std::chrono::steady_clock::time_point>>
      manual_uris_;
  mutable int64_t manual_lookups_ =
      0;  // manual_directory_uri walks (agni/stats; manual_lock)
  const TargetDescription* target_ = &host_target();
  bool test_build_ = true;
  bool utf8_ = false, initialized_ = false, shutting_down_ = false;
  std::optional<int> exit_code_;
  // `agni/stats` (D216): deterministic work counters, answered only when the
  // client set initializationOptions `agni.testing: true`.
  bool testing_ = false;
  bool snippets_ =
      false;  // client completionItem.snippetSupport: call snippets
  bool watch_files_ =
      false;  // client can register workspace/didChangeWatchedFiles watchers
  struct Stats {
    int64_t finished_analyses =
        0;  // finished (not cancelled) document analyses
    // Of those that produced an analysis (D244): loaded and checked every unit
    // / rechecked the root of an earlier one (D241), and the units the rechecks
    // checked.
    int64_t full_analyses = 0, incremental_analyses = 0, units_rechecked = 0;
    std::map<std::string, int64_t>
        fallbacks;  // why an offered base was not reused
    // Composite type name bytes the worker's interning table held after the
    // latest finished document analysis (testing: bounded across rechecks, no
    // full check between).
    int64_t interned_type_name_bytes = 0;
    int64_t analyses_started = 0;  // document analyses handed to the worker
    int64_t cancelled_analyses =
        0;  // superseded or preempted jobs that stopped early
    int64_t superseded_analyses =
        0;  // finished jobs whose document generation advanced meanwhile
    int64_t position_indexes = 0;  // interval indexes built for resolve_at
    int64_t hint_references =
        0;  // references an inlay hint request looked at (D367)
    int64_t truncated_responses = 0;
    int64_t probe_analyses =
        0;  // completion re-analyses with the probe identifier (D207)
    int64_t probe_hits = 0;  // completions whose probe the checker recorded
    int64_t probe_rechecks =
        0;  // probes that rechecked the previous probe's root (D256)
    int64_t probe_body_rechecks =
        0;  // of those, rechecks that skipped other bodies (D270)
    int64_t probe_disk_trusted =
        0;  // of those, rechecks that skipped disk revalidation (D272)
    std::map<std::string, int64_t>
        probe_fallbacks;  // why an offered probe base was not reused
    // Idle prewarms (D341): submitted, installed as the probe base, cancelled.
    int64_t prewarms = 0, prewarms_kept = 0, prewarms_cancelled = 0;
    // Workspace index (R3c.3): finished / cancelled builds, and of the latest
    // finished one the programs built and files indexed.
    int64_t workspace_builds = 0, cancelled_workspace_builds = 0;
    // Run-loop turns a due workspace build waited for a backed-off prewarm
    // (D345).
    int64_t workspace_holds = 0;
    int64_t workspace_programs = 0, workspace_files = 0;
    std::map<std::string, int64_t>
        requests;  // served by method (table methods only)
  } stats_;

  // ----- inbox -----
  void RememberCancellation(const Agni::Protocol::Json& id);
  void Pull(bool wait,
            std::optional<std::chrono::steady_clock::time_point> deadline =
                std::nullopt);
  bool TakeCancellation(const Agni::Protocol::Json& id);
  bool ChangePending(const std::string& uri) const;
  // ----- documents -----
  Document* find(const Agni::Protocol::Json* params);
  size_t OpenBytes() const;
  void Invalidate(Document& document, bool own_change);
  // `disk`: the file at `key` changed on disk (watched-file event); the
  // restaled documents' root recheck bases are retired too, since their
  // imports' stamps may predate the write.
  void MarkDependentsStale(const std::string& key, bool disk = false);
  void MarkAllStale();
  // Disk changed under every document (didSave, a non-source watched file): no
  // base survives, nor does any job submitted before now (disk_event_ticket).
  void ForgetBases();
  uint64_t disk_event_ticket_ =
      0;  // jobs with tickets up to this one read disk before an event
  void Refuse(Document& document, const std::string& reason);
  void CollectOverlays(Overlays& result) const;
  const std::string* Refusal(const std::string& file) const;
  Analysis* Current(Document& document);
  std::optional<Agni::Protocol::Json> ProjectRequest(
      Document& document, const Agni::Protocol::Json& params,
      NavigationKind kind);
  // ----- analysis worker (D212) -----
  // The one job the worker holds, as the main thread submitted it.
  struct InFlight {
    uint64_t ticket = 0;
    std::string key;          // its document
    uint64_t generation = 0;  // the document's generation at submission
    bool probing =
        false;  // a completion / signature probe for the request being served
    bool background =
        false;  // a dependent restaled by another document, not an own edit
    std::shared_ptr<std::atomic<bool>> cancel;
    bool workspace =
        false;  // a workspace build; `generation` = workspace_generation then
    bool prewarm = false;  // an idle prewarm probe (D341); `probing` is set too
  };
  std::optional<InFlight> in_flight_;
  uint64_t tickets_ = 0, generations_ = 0;
  const Agni::Protocol::Json* serving_ =
      nullptr;  // id of the request being answered: its waits can be cancelled
  // The served request was cancelled while it waited; request() answers
  // RequestCancelled.
  struct Interrupted final : std::exception {
    const char* what() const noexcept override {
      return "request cancelled while it waited";
    }
  };
  AnalysisJob JobFor(const Document& document,
                     std::shared_ptr<const std::string> text, bool probing);
  void Submit(Document& document);
  bool RunningFor(const Document& document) const;
  std::optional<AnalysisDone> Collect();
  std::shared_ptr<Analysis> Await(uint64_t ticket);
  void MakeRoom(const Document& document);
  // `focus`: the cursor byte offset in `text` (where the caller put the probe
  // identifier, or the callee for signature help), never searched for: user
  // text may spell the identifier.
  std::shared_ptr<Analysis> Probe(const Document& document, std::string text,
                                  size_t focus);
  Document* NextStale(
      std::chrono::steady_clock::time_point now,
      std::optional<std::chrono::steady_clock::time_point>& deadline);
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
  bool prewarm_ = true;
  size_t semantic_token_cap_ =
      kMaxSemanticTokens;  // lower only under agni.testing (D343)
  std::string active_key_;
  uint64_t activity_ = 0;  // the last Document::active_tick handed out
  std::weak_ptr<Analysis> prewarmed_;  // the prewarm base installed last
  std::vector<std::string>
      prewarm_keys_;  // the open documents the running prewarm read (D272)
  std::chrono::milliseconds prewarm_backoff_{0};
  std::chrono::steady_clock::time_point prewarm_after_{};
  static constexpr std::chrono::milliseconds kMinPrewarmBackoff{250};
  static constexpr std::chrono::milliseconds kMaxPrewarmBackoff{8000};
  bool SubmitPrewarm(
      std::chrono::steady_clock::time_point now,
      std::optional<std::chrono::steady_clock::time_point>& deadline,
      bool& backed_off);
  // ----- workspace index (R3c.3, D245-D249) -----
  std::vector<fs::path>
      folders_;  // normalized workspace folders, at most max_workspace_folders
  std::shared_ptr<const WorkspaceIndex> workspace_;  // latest finished build
  // Bumped by every change a build reads (document text, disk events, target,
  // folders); a build serves only its own generation with the open versions it
  // read (D246).
  uint64_t workspace_generation_ = 1;
  uint64_t workspace_failed_ =
      0;  // the generation whose build failed (not retried)
  std::chrono::steady_clock::time_point workspace_ready_at_{};
  // D345: a request cancelling a background build pushes the next one back
  // (same doubling as the prewarm's, reset when a build finishes), so a request
  // stream does not restart it.
  std::chrono::milliseconds workspace_backoff_{0};
  void WorkspaceChanged();
  bool WorkspaceFresh() const;
  void SubmitWorkspace(bool background);
  std::shared_ptr<const WorkspaceIndex> CurrentWorkspace();
  bool WorkspaceDue(
      std::chrono::steady_clock::time_point now,
      std::optional<std::chrono::steady_clock::time_point>& deadline) const;
  void SetFolders(const Agni::Protocol::Json& params);
  void DidChangeWorkspaceFolders(const Agni::Protocol::Json& params);
  // One site of a declaration: file key, path, identifier bytes and the text
  // they index.
  struct Site {
    std::string key, path;
    Span span;
    const std::string* text = nullptr;
  };
  std::vector<Site> DeclarationSites(const Analysis& analysis,
                                     const SymbolReference& found,
                                     bool include_declaration,
                                     const WorkspaceIndex* index) const;
  Agni::Protocol::Json References(Document& document,
                                  const Agni::Protocol::Json& params);
  // IS1 C3: a requirement (`found` = a bound call / its declaration, or the
  // requirement name under `offset` when nothing resolved) -> the requirement
  // first, then every `fn T.m` meeting it; empty when the cursor names no
  // requirement.
  std::vector<Location> RequirementSites(const Analysis& analysis,
                                         size_t offset,
                                         const SymbolReference* found) const;
  // ----- rename (R3c.4, D214, D250) -----
  // Set by a handler that refuses: request() answers this error instead of the
  // result.
  std::optional<std::pair<int, std::string>> failure_;
  // What a rename at a position changes: the declaration (or, through an `as`
  // alias, only the alias binding: `alias`), spelled `name` at the cursor's
  // site.
  struct RenameTarget {
    std::shared_ptr<Analysis> analysis;
    SymbolReference found;
    std::string name;
    bool alias = false;
  };
  std::optional<RenameTarget> FindRenameTarget(
      Document& document, const Agni::Protocol::Json& params);
  bool Editable(const std::string& path_key_text) const;
  Agni::Protocol::Json PrepareRename(Document& document,
                                     const Agni::Protocol::Json& params);
  Agni::Protocol::Json Rename(Document& document,
                              const Agni::Protocol::Json& params);
  Agni::Protocol::Json DocumentHighlight(Document& document,
                                         const Agni::Protocol::Json& params);
  std::optional<Agni::Protocol::Json> LoanRegion(const Analysis& analysis,
                                                 size_t offset,
                                                 const LineIndex& lines);
  Agni::Protocol::Json WorkspaceSymbols(const Agni::Protocol::Json& params);
  // ----- diagnostics -----
  const std::string* UnitText(const Analysis& analysis,
                              const std::string& file) const;
  using LocationLines = std::map<std::string, LineIndex>;
  Agni::Protocol::Json LocationJson(const Analysis& analysis,
                                    const Location& where,
                                    LocationLines* indices = nullptr) const;
  Span ForeignAnchor(const Analysis& analysis, const std::string& file) const;
  Agni::Protocol::Json Diagnostics(const Analysis& analysis) const;
  std::string ManualUri(const std::string& file) const;
  void ForgetManualUris();  // a watched-file event: docs/manual may have come
                            // or gone (D357)
  std::optional<std::pair<Span, std::string>> DiagnosticHover(
      Analysis& analysis, size_t offset) const;
  void Publish(Document& document);
  void PublishRefused(Document& document);
  // ----- notifications -----
  void DidOpen(const Agni::Protocol::Json& params);
  void DidChange(const Agni::Protocol::Json& params);
  void DidClose(const Agni::Protocol::Json& params);
  void DidChangeConfiguration(const Agni::Protocol::Json& params);
  void DidChangeWatchedFiles(const Agni::Protocol::Json& params);
  void RegisterWatchers();
  // ----- requests -----
  Agni::Protocol::Json Initialize(const Agni::Protocol::Json& params);
  static Agni::Protocol::Json Symbol(const std::string& name, int kind,
                                     const std::string& detail,
                                     const LineIndex& lines, Span range,
                                     Span selection, bool utf8_positions);
  Agni::Protocol::Json DocumentSymbols(Document& document) const;
  void IndexPositions(Analysis& analysis);
  std::optional<SymbolReference> ResolveAt(Analysis& analysis, size_t offset);
  std::optional<std::pair<Span, std::string>> NewSite(Analysis& analysis,
                                                      size_t offset);
  std::optional<std::pair<Span, std::string>> LiteralSite(Analysis& analysis,
                                                          size_t offset);
  std::optional<std::pair<Span, std::string>> GenericSite(Analysis& analysis,
                                                          size_t offset);
  std::optional<std::pair<Span, std::string>> LayoutSite(Analysis& analysis,
                                                         size_t offset);
  // Builtin type (`i32`, `char`, `never`, the `*` of `T*`) or keyword
  // (`unsafe`, `&raw`) under the cursor: one short doc from
  // features_builtins.cpp's table + a manual link.
  std::optional<std::pair<Span, std::string>> BuiltinSite(Analysis& analysis,
                                                          size_t offset);
  Agni::Protocol::Json Hover(Document& document,
                             const Agni::Protocol::Json& params);
  Agni::Protocol::Json Definition(Document& document,
                                  const Agni::Protocol::Json& params);
  Agni::Protocol::Json TypeDefinition(Document& document,
                                      const Agni::Protocol::Json& params);
  std::optional<std::string> Formatted(const Document& document);
  Agni::Protocol::Json Formatting(const Document& document);
  static std::vector<std::string> SplitLines(const std::string& text);
  Agni::Protocol::Json RangeFormatting(const Document& document,
                                       const Agni::Protocol::Json& params);
  static size_t LineStart(const std::string& text, size_t offset);
  static size_t LineRest(const std::string& text, size_t offset);
  Agni::Protocol::Json Completion(Document& document,
                                  const Agni::Protocol::Json& params);
  Agni::Protocol::Json SignatureHelp(Document& document,
                                     const Agni::Protocol::Json& params);
  Agni::Protocol::Json FoldingRanges(
      Document& document);  // counts + announces its own truncation
  Agni::Protocol::Json SelectionRanges(
      Document& document, const Agni::Protocol::Json& params) const;
  // ----- semantic tokens (R3c.5, D220, D251) -----
  uint64_t token_results_ = 0;  // resultIds handed out
  static Agni::Protocol::Json SemanticTokensLegend();
  std::optional<std::vector<uint32_t>> SemanticData(Document& document,
                                                    size_t from, size_t to);
  Agni::Protocol::Json SemanticTokensFull(Document& document);
  Agni::Protocol::Json SemanticTokensDelta(Document& document,
                                           const Agni::Protocol::Json& params);
  Agni::Protocol::Json SemanticTokensRange(Document& document,
                                           const Agni::Protocol::Json& params);
  // ----- inlay hints (R3c.5 slice 2, D221, D252) -----
  struct HintSettings {
    bool binding_types = true, parameter_names = true, borrow_sources = true,
         moves = true;
  } hint_settings_;
  bool hint_refresh_ = false;  // client workspace.inlayHint.refreshSupport
  bool code_descriptions_ =
      false;  // client publishDiagnostics.codeDescriptionSupport (D344)
  bool origin_locations_ =
      false;  // client publishDiagnostics.relatedInformation
  bool document_changes_ =
      false;  // client workspaceEdit.documentChanges, else rename `changes`
  uint64_t hint_refreshes_ =
      0;  // workspace/inlayHint/refresh requests sent (their ids)
  // Applies the hint switches the settings name; true when one changed.
  bool ApplyHintSettings(const Agni::Protocol::Json* settings);
  Agni::Protocol::Json InlayHints(Document& document,
                                  const Agni::Protocol::Json& params);
  // ----- code actions (R3c.6, D215, D253) -----
  Agni::Protocol::Json CodeActions(Document& document,
                                   const Agni::Protocol::Json& params);
  // ----- call hierarchy (R3c.6, D254) -----
  Agni::Protocol::Json PrepareCallHierarchy(Document& document,
                                            const Agni::Protocol::Json& params);
  Agni::Protocol::Json CallHierarchy(const Agni::Protocol::Json& params,
                                     bool incoming);
  Agni::Protocol::Json StatsResult(const Agni::Protocol::Json& params);
  // agni/dumpAnalysis (testing only, D244): the document's analysis as
  // comparable state; with `full`, a fresh full analysis of its current text
  // that is never installed.
  Agni::Protocol::Json DumpAnalysis(Document& document,
                                    const Agni::Protocol::Json& params);
  // ----- dispatch -----
  struct RequestSpec;
  static const std::vector<RequestSpec>& RequestTable();
  Agni::Protocol::Json Capped(const RequestSpec& spec,
                              Agni::Protocol::Json result);
  void Request(const Agni::Protocol::Json& id, const std::string& method,
               const Agni::Protocol::Json& params);
  void Notify(const std::string& method, const Agni::Protocol::Json& params);
  void Dispatch(Pending& item);

  // Last member: destroyed first, so the worker stops before anything it
  // reports to.
  AnalysisWorker worker_{[this] { inbox_.Wake(); }};

 public:
  explicit Server(Inbox& source) : inbox_(source) {}
  int Run();
};
struct CalleeTarget {
  const Unit* owner;
  const Function* function;
  Span declaration;  // the callee's name in its own unit's text
};
// The function a resolved reference declares (signature help, inlay hints).
std::optional<CalleeTarget> FunctionAt(const Program& program,
                                       const SymbolReference& reference);
// R4c c1 (D559): the generic parameters a module declares (fn / struct / enum /
// alias), each with its owner's name. A fn's parameters are checked (c3, D468):
// `scope_end` = its body's end, and `generic_uses` finds the parameter's uses
// in its signature and body by token. A generic struct / enum's parameters are
// checked too (c5, D471): `scope_end` = the declaration's closing
// `}` (found by token); a generic alias's (c5 slice 2, D474) = its `;`. Const
// params are checked only on structs / enums (c5 slice 7, D484;
// `const_checked`), elsewhere still E0901.
struct GenericSite {
  const GenericParam* param;
  std::string_view owner;
  size_t scope_end = 0;
  bool const_checked = false;
};
std::vector<GenericSite> GenericSites(const Module& module,
                                      const std::vector<Token>& tokens);
std::vector<Span> GenericUses(const std::vector<Token>& tokens,
                              const GenericSite& site);
// Where an added `import` line goes (code actions, auto-import completion;
// D253): after the last import line, else after the `module` line, else at the
// very top.
ImportInsertion FindImportInsertion(
    const std::string& text,
    const std::vector<std::pair<std::string, Span>>& imports);
// The import path of a workspace module (its display name; another package's
// entry module by the package name alone), or nullopt when only an internal
// label spells it.
std::optional<std::string> ImportModulePath(const std::string& module,
                                            bool package_entry);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_SERVER_H_
