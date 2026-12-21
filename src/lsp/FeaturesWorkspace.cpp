// The workspace index on the server side (history.md#editor-tooling-r3 R3c.3,
// D245-D249): folders, freshness and the background refresh, then
// textDocument/references, textDocument/documentHighlight and workspace/symbol.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Worker.hpp"
#include "lsp/Workspace.hpp"
#include "protocol/Json.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
std::string Lowered(std::string text) {
  for (auto& c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}
// D248 ranks: 0 exact, 1 prefix, 2 substring, 3 subsequence (ASCII case
// folded); none: no match.
std::optional<int> MatchRank(const std::string& name,
                             const std::string& query) {
  if (query.empty()) {
    return 0;
  }
  const auto folded = Lowered(name);
  if (folded == query) {
    return 0;
  }
  if (folded.starts_with(query)) {
    return 1;
  }
  if (folded.find(query) != std::string::npos) {
    return 2;
  }
  size_t at = 0;
  for (const char c : folded) {
    if (at < query.size() && c == query[at]) {
      ++at;
    }
  }
  return at == query.size() ? std::optional<int>(3) : std::nullopt;
}
// path_key needs a file-system call: once per distinct path string per request.
class Keys {
  std::unordered_map<std::string, std::string> keys_;

 public:
  const std::string& operator()(const std::string& path) {
    auto found = keys_.find(path);
    if (found == keys_.end()) {
      found = keys_.emplace(path, PathKey(fs::path(path))).first;
    }
    return found->second;
  }
};
// Line indexes per file key for one response.
class Lines {
  std::unordered_map<std::string, std::unique_ptr<LineIndex>> lines_;

 public:
  const LineIndex& operator()(const std::string& key, const std::string& text) {
    auto& slot = lines_[key];
    if (!slot) {
      slot = std::make_unique<LineIndex>(text);
    }
    return *slot;
  }
};
}  // namespace
void Server::WorkspaceChanged() {
  ++workspace_generation_;
  // Never earlier than a backoff make_room set (D345): a change only debounces.
  workspace_ready_at_ =
      std::max(workspace_ready_at_,
               std::chrono::steady_clock::now() + kWorkspaceDebounce);
  if (in_flight_ && in_flight_->workspace) {
    in_flight_->cancel->store(true);  // it read something that changed
  }
}
// D246: a build serves only the generation it was submitted at, and only while
// every open document is at the version it read (a second guard: every version
// change bumps the generation).
bool Server::WorkspaceFresh() const {
  if (!workspace_ || workspace_->generation != workspace_generation_ ||
      workspace_->versions.size() != documents_.size()) {
    return false;
  }
  for (const auto& [key, document] : documents_) {
    auto found = workspace_->versions.find(key);
    if (found == workspace_->versions.end() ||
        found->second != document.version) {
      return false;
    }
  }
  return true;
}
void Server::SubmitWorkspace(bool background) {
  auto job = std::make_shared<WorkspaceJob>();
  job->folders = folders_;
  CollectOverlays(*job->overlays);
  job->target = target_;
  job->test_build = test_build_;
  job->generation = workspace_generation_;
  for (const auto& [key, document] : documents_) {
    job->versions.emplace(key, document.version);
  }
  AnalysisJob work;
  work.ticket = ++tickets_;
  work.workspace = std::move(job);
  in_flight_ =
      InFlight{work.ticket, "",  workspace_generation_, false, background,
               work.cancel, true};
  worker_.Submit(std::move(work));
}
// The index for the current generation, built now when needed; the wait can be
// cancelled by the served request (D212). Null without folders or when this
// generation's build failed.
std::shared_ptr<const WorkspaceIndex> Server::CurrentWorkspace() {
  if (folders_.empty() || interrupted_) {
    return nullptr;
  }
  for (;;) {
    if (WorkspaceFresh()) {
      return workspace_;
    }
    if (workspace_failed_ == workspace_generation_) {
      return nullptr;
    }
    if (in_flight_ && !(in_flight_->workspace &&
                        in_flight_->generation == workspace_generation_)) {
      // Another job: a document analysis reruns later, an outdated build is
      // dropped.
      if (!in_flight_->probing && !in_flight_->workspace) {
        if (auto found = documents_.find(in_flight_->key);
            found != documents_.end()) {
          found->second.stale = true;
        }
      }
      in_flight_->cancel->store(true);
      Await(in_flight_->ticket);
      if (interrupted_) {
        return nullptr;
      }
      continue;
    }
    if (!in_flight_) {
      SubmitWorkspace(false);
    }
    Await(in_flight_->ticket);
    if (interrupted_) {
      return nullptr;
    }
  }
}
// The background refresh (D246): with folders, an outdated index rebuilds once
// nothing changed for workspace_debounce; a failed generation waits for the
// next change.
bool Server::WorkspaceDue(
    std::chrono::steady_clock::time_point now,
    std::optional<std::chrono::steady_clock::time_point>& deadline) const {
  if (folders_.empty() || WorkspaceFresh() ||
      workspace_failed_ == workspace_generation_) {
    return false;
  }
  if (workspace_ready_at_ <= now) {
    return true;
  }
  if (!deadline || workspace_ready_at_ < *deadline) {
    deadline = workspace_ready_at_;
  }
  return false;
}
// initialize: workspaceFolders, else rootUri, else rootPath (file: URIs / paths
// only). `workspaceFolders: null` means no folder is open: nothing is indexed,
// no fallback.
void Server::SetFolders(const Json& params) {
  std::vector<std::string> uris;
  std::optional<fs::path> root_path;
  const auto* list = params.Get("workspaceFolders");
  if (list && list->IsNull()) {
    // no folder open
  } else if (list && list->IsArray()) {
    for (const auto& folder : list->Items()) {
      if (const auto* uri =
              folder.IsObject() ? folder.StringAt("uri") : nullptr) {
        uris.push_back(*uri);
      }
    }
  } else if (const auto* uri = params.StringAt("rootUri")) {
    uris.push_back(*uri);
  } else if (const auto* path = params.StringAt("rootPath")) {
    root_path = fs::path(*path);
  }
  std::vector<fs::path> paths;
  for (const auto& uri : uris) {
    if (auto path = UriPath(uri)) {
      paths.push_back(*path);
    }
  }
  if (root_path) {
    paths.push_back(*root_path);
  }
  folders_.clear();
  size_t dropped = 0;
  for (const auto& path : paths) {
    const auto folder = NormalizeProjectPath(path);
    if (std::find(folders_.begin(), folders_.end(), folder) != folders_.end()) {
      continue;
    }
    if (folders_.size() == kMaxWorkspaceFolders) {
      ++dropped;
      continue;
    }
    folders_.push_back(folder);
  }
  if (dropped) {
    ShowMessage(2, "Agni language server: indexing the first " +
                       std::to_string(kMaxWorkspaceFolders) +
                       " workspace folders; " + std::to_string(dropped) +
                       " more are not indexed");
  }
}
void Server::DidChangeWorkspaceFolders(const Json& params) {
  const auto* event = params.Get("event");
  if (!event || !event->IsObject()) {
    return;
  }
  const auto each = [&](const char* name, auto&& action) {
    const auto* list = event->Get(name);
    if (!list || !list->IsArray()) {
      return;
    }
    for (const auto& folder : list->Items()) {
      const auto* uri = folder.IsObject() ? folder.StringAt("uri") : nullptr;
      if (const auto path = uri ? UriPath(*uri) : std::nullopt) {
        action(NormalizeProjectPath(*path));
      }
    }
  };
  each("removed",
       [&](const fs::path& folder) { std::erase(folders_, folder); });
  size_t dropped = 0;
  each("added", [&](const fs::path& folder) {
    if (std::find(folders_.begin(), folders_.end(), folder) != folders_.end()) {
      return;
    }
    if (folders_.size() == kMaxWorkspaceFolders) {
      ++dropped;
      return;
    }
    folders_.push_back(folder);
  });
  if (dropped) {
    ShowMessage(2, "Agni language server: indexing the first " +
                       std::to_string(kMaxWorkspaceFolders) +
                       " workspace folders; " + std::to_string(dropped) +
                       " more are not indexed");
  }
  WorkspaceChanged();
  if (folders_.empty()) {
    workspace_.reset();
  }
}
// D247: every site of `found`'s declaration, from `analysis` (the document's
// current version) and `index` (same open versions, D246), sorted by (file key,
// span) without duplicates.
std::vector<Server::Site> Server::DeclarationSites(
    const Analysis& analysis, const SymbolReference& found,
    bool include_declaration, const WorkspaceIndex* index) const {
  Keys keys;
  const auto target_key = keys(found.m_Target);
  std::vector<Site> hits;
  std::unordered_map<std::string, const std::string*> texts;
  for (const auto& reference : analysis.index.m_References) {
    if (reference.m_Declaration.m_Start != found.m_Declaration.m_Start ||
        reference.m_Declaration.m_End != found.m_Declaration.m_End ||
        reference.m_Target.empty() || keys(reference.m_Target) != target_key) {
      continue;
    }
    const auto& file_key = keys(reference.m_File);
    const bool declaration =
        file_key == target_key &&
        reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
        reference.m_Span.m_End == reference.m_Declaration.m_End;
    if (declaration && !include_declaration) {
      continue;
    }
    auto text = texts.find(reference.m_File);
    if (text == texts.end()) {
      text = texts.emplace(reference.m_File, UnitText(analysis, reference.m_File))
                 .first;
    }
    if (text->second) {
      hits.push_back({file_key, reference.m_File, reference.m_Span, text->second});
    }
  }
  if (index) {
    if (const auto* sites =
            index->Sites(DeclarationIdentity(target_key, found.m_Declaration))) {
      for (const auto& site : *sites) {
        if (site.declaration && !include_declaration) {
          continue;
        }
        const auto& file = index->files[site.file];
        hits.push_back({file.key, file.path, site.span, file.text.get()});
      }
    }
  }
  std::sort(hits.begin(), hits.end(), [](const Site& a, const Site& b) {
    return std::tie(a.key, a.span.m_Start, a.span.m_End) <
           std::tie(b.key, b.span.m_Start, b.span.m_End);
  });
  hits.erase(std::unique(hits.begin(), hits.end(),
                         [](const Site& a, const Site& b) {
                           return a.key == b.key &&
                                  a.span.m_Start == b.span.m_Start &&
                                  a.span.m_End == b.span.m_End;
                         }),
             hits.end());
  return hits;
}
Json Server::References(Document& document, const Json& params) {
  if (auto ui = ProjectRequest(document, params, NavigationKind::kReferences)) {
    return std::move(*ui);
  }
  if (!Current(document)) {
    return {};
  }
  const auto analysis =
      document.analysis;  // held: waiting for the index may install another
  const LineIndex here(analysis->source->m_Text);
  const auto offset = here.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  const auto found = ResolveAt(*analysis, *offset);
  // IS1 C3: a requirement also lists every `fn T.m` meeting it (list,
  // statement, foreign).
  const auto requirement =
      RequirementSites(*analysis, *offset, found ? &*found : nullptr);
  if (requirement.empty() &&
      (!found || found->m_Target.empty() ||
       found->m_Declaration.m_End <= found->m_Declaration.m_Start)) {
    return {};
  }
  const auto* context = params.Get("context");
  const auto* flag = context && context->IsObject()
                         ? context->Get("includeDeclaration")
                         : nullptr;
  const bool include_declaration = flag && flag->AsBoolean();
  const auto index = CurrentWorkspace();
  if (interrupted_) {
    return {};
  }
  std::vector<Site> hits;
  if (found && !found->m_Target.empty() &&
      found->m_Declaration.m_End > found->m_Declaration.m_Start) {
    hits =
        DeclarationSites(*analysis, *found, include_declaration, index.get());
  }
  for (size_t i = 0; i < requirement.size(); ++i) {
    const auto& where = requirement[i];
    const auto key = PathKey(fs::path(where.m_File));
    const auto* text = UnitText(*analysis, where.m_File);
    const bool seen =
        std::any_of(hits.begin(), hits.end(), [&](const Site& hit) {
          return hit.key == key && hit.span.m_Start == where.m_Bytes.m_Start;
        });
    if (!text || seen || (i == 0 && !include_declaration)) {
      continue;  // [0] = the requirement's own declaration
    }
    hits.push_back({key, where.m_File, where.m_Bytes, text});
  }
  if (hits.size() > kMaxReferences) {
    ++stats_.truncated_responses;
    ShowMessage(2, "textDocument/references: " + std::to_string(hits.size()) +
                       " results, showing the first " +
                       std::to_string(kMaxReferences));
    hits.resize(kMaxReferences);
  }
  Lines lines;
  auto result = Json::Array();
  for (const auto& hit : hits) {
    auto uri = PathUri(fs::path(hit.path));
    if (auto open = documents_.find(hit.key); open != documents_.end()) {
      uri = open->second.uri;
    }
    result.Push(
        Json::Object()
            .Set("uri", Json::String(std::move(uri)))
            .Set("range", lines(hit.key, *hit.text).Range(hit.span, utf8_)));
  }
  return result;
}
// D261, D282: the cursor on the `&` / `&mut` of a borrow highlights the loan's
// region: the borrow itself and every read of a holder that keeps it live (Read
// for a shared loan, Write for an exclusive one). Facts come from the last full
// borrow check; none -> the symbol highlight.
std::optional<Json> Server::LoanRegion(const Analysis& analysis, size_t offset,
                                       const LineIndex& lines) {
  const auto& text = analysis.source->m_Text;
  const auto& tokens = analysis.layout.m_Tokens;
  // The end of the borrow operator at `start`: `&`, or through the `mut` token
  // of `&mut` /
  // `& mut` (parser tokens, so spacing between them does not matter).
  const auto operator_end = [&](size_t start, bool exclusive) {
    auto at = std::partition_point(
        tokens.begin(), tokens.end(),
        [&](const Token& token) { return token.m_Span.m_Start < start; });
    if (at == tokens.end() || at->m_Span.m_Start != start) {
      return start + 1;
    }
    if (exclusive && at + 1 != tokens.end() && at[1].m_Kind == Token::Kind::Word &&
        at[1].m_Text == "mut") {
      return at[1].m_Span.m_End;
    }
    return at->m_Span.m_End;
  };
  std::vector<Span> spans;
  bool mut = false;
  for (const auto& loan : analysis.facts.m_Loans) {
    const auto start = loan.m_Taken.m_Start;
    if (loan.m_Source->m_Path != analysis.source->m_Path || start >= text.size() ||
        text[start] != '&') {
      continue;  // an implicit borrow of an argument has no `&` to point at
    }
    if (offset < start ||
        offset >= operator_end(start, loan.m_Mut)) {  // `&mut` / `&`
      continue;
    }
    mut = mut || loan.m_Mut;
    spans.push_back(loan.m_Taken);
    spans.insert(spans.end(), loan.m_Live.begin(), loan.m_Live.end());
  }
  if (spans.empty()) {
    return std::nullopt;
  }
  std::sort(spans.begin(), spans.end(), [](Span a, Span b) {
    return std::tie(a.m_Start, a.m_End) < std::tie(b.m_Start, b.m_End);
  });
  spans.erase(std::unique(spans.begin(), spans.end(),
                          [](Span a, Span b) {
                            return a.m_Start == b.m_Start && a.m_End == b.m_End;
                          }),
              spans.end());
  if (spans.size() > kMaxReferences) {
    spans.resize(kMaxReferences);
  }
  auto result = Json::Array();
  for (const auto span : spans) {
    result.Push(Json::Object()
                    .Set("range", lines.Range(span, utf8_))
                    .Set("kind", Json::Number(mut ? 3 : 2)));  // Write / Read
  }
  return result;
}
// The document's own sites of the declaration under the cursor (its analysis
// only).
Json Server::DocumentHighlight(Document& document, const Json& params) {
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->m_Text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  if (auto region = LoanRegion(*analysis, *offset, lines)) {
    return std::move(*region);
  }
  const auto found = ResolveAt(*analysis, *offset);
  if (!found || found->m_Target.empty() ||
      found->m_Declaration.m_End <= found->m_Declaration.m_Start) {
    return {};
  }
  Keys keys;
  const auto target_key = keys(found->m_Target);
  std::vector<Span> spans;
  for (const auto& reference : analysis->index.m_References) {
    if (reference.m_File == analysis->source->m_Path &&
        reference.m_Declaration.m_Start == found->m_Declaration.m_Start &&
        reference.m_Declaration.m_End == found->m_Declaration.m_End &&
        !reference.m_Target.empty() && keys(reference.m_Target) == target_key) {
      spans.push_back(reference.m_Span);
    }
  }
  std::sort(spans.begin(), spans.end(), [](Span a, Span b) {
    return std::tie(a.m_Start, a.m_End) < std::tie(b.m_Start, b.m_End);
  });
  spans.erase(std::unique(spans.begin(), spans.end(),
                          [](Span a, Span b) {
                            return a.m_Start == b.m_Start && a.m_End == b.m_End;
                          }),
              spans.end());
  if (spans.size() > kMaxReferences) {
    ++stats_.truncated_responses;
    ShowMessage(
        2, "textDocument/documentHighlight: " + std::to_string(spans.size()) +
               " results, showing the first " + std::to_string(kMaxReferences));
    spans.resize(kMaxReferences);
  }
  auto result = Json::Array();
  for (const auto span : spans) {
    result.Push(Json::Object()
                    .Set("range", lines.Range(span, utf8_))
                    .Set("kind", Json::Number(1)));  // Text
  }
  return result;
}
// D248: declarations under the folders whose name matches the query, best rank
// first.
Json Server::WorkspaceSymbols(const Json& params) {
  const auto query = Lowered(*params.StringAt("query"));
  const auto index = CurrentWorkspace();
  if (interrupted_) {
    return {};
  }
  auto result = Json::Array();
  if (!index) {
    return result;
  }
  std::vector<std::pair<int, size_t>> matches;
  for (size_t i = 0; i < index->symbols.size(); ++i) {
    if (const auto rank = MatchRank(index->symbols[i].name, query)) {
      matches.emplace_back(*rank, i);
    }
  }
  const auto& symbols = index->symbols;
  std::sort(matches.begin(), matches.end(), [&](const auto& a, const auto& b) {
    const auto& x = symbols[a.second];
    const auto& y = symbols[b.second];
    return std::tie(a.first, x.name, x.container, index->files[x.file].key,
                    x.span.m_Start) < std::tie(b.first, y.name, y.container,
                                             index->files[y.file].key,
                                             y.span.m_Start);
  });
  if (matches.size() > kMaxWorkspaceSymbols) {
    ++stats_.truncated_responses;
    ShowMessage(2, "workspace/symbol: " + std::to_string(matches.size()) +
                       " results, showing the first " +
                       std::to_string(kMaxWorkspaceSymbols));
    matches.resize(kMaxWorkspaceSymbols);
  }
  Lines lines;
  for (const auto& [rank, i] : matches) {
    (void)rank;
    const auto& symbol = symbols[i];
    const auto& file = index->files[symbol.file];
    auto uri = PathUri(fs::path(file.path));
    if (auto open = documents_.find(file.key); open != documents_.end()) {
      uri = open->second.uri;
    }
    result.Push(
        Json::Object()
            .Set("name", Json::String(symbol.name))
            .Set("kind", Json::Number(symbol.kind))
            .Set("location", Json::Object()
                                 .Set("uri", Json::String(std::move(uri)))
                                 .Set("range", lines(file.key, *file.text)
                                                   .Range(symbol.span, utf8_)))
            .Set("containerName", Json::String(symbol.container)));
  }
  return result;
}
}  // namespace Agni::lsp
