// Agni language server: bounded stdio transport, document store with overlays,
// frontend analysis without code generation, and editor requests answered from
// checker data.
#include "lsp/server.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>  // IWYU pragma: keep
#include <stdio.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "config.hpp"
#include "lsp/bounds.h"
#include "lsp/documents.h"
#include "lsp/internal/project_context.h"
#include "lsp/language_server.h"
#include "lsp/protocol.h"
#include "lsp/transport.h"
#include "protocol/Json.hpp"
#include "source/package_spelling.h"
#include "source/source_limits.h"
#include "support/tool_name.h"
#include "target.hpp"

namespace crux::lsp {
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
// Only ids a request may carry (integer, or a string of at most 256 bytes) are
// remembered; any other id could never match, and long ones would hold up to
// 4096 x 16 MiB.
void Server::RememberCancellation(const Json& id) {
  if (!(id.Integer() ||
        (id.IsString() && id.Text().size() <= kMaxCancelIdBytes))) {
    return;
  }
  auto key = id.Dump();
  if (cancelled_.insert(key).second) {
    cancelled_order_.push_back(std::move(key));
    if (cancelled_order_.size() > kMaxRememberedCancellations) {
      cancelled_.erase(cancelled_order_.front());
      cancelled_order_.pop_front();
    }
  }
}
// Absorbs arrived frames; cancellations take effect immediately, ahead of queue
// order.
void Server::Pull(
    bool wait, std::optional<std::chrono::steady_clock::time_point> deadline) {
  std::deque<Frame> frames;
  inbox_.Take(frames, wait, deadline);
  for (auto& frame : frames) {
    Pending item;
    item.cost = FrameCost(frame);
    item.eof = frame.eof;
    item.fatal = std::move(frame.fatal);
    if (!item.eof && item.fatal.empty()) {
      auto parsed = TryParseJson(frame.body);
      if (!parsed.m_Value) {
        item.error = std::move(parsed.m_Error);
      } else {
        item.message = std::move(*parsed.m_Value);
      }
      if (item.message.IsObject()) {
        const auto* method = item.message.StringAt("method");
        if (method && *method == "$/cancelRequest") {
          if (const auto* params = item.message.Get("params")) {
            if (const auto* id = params->Get("id")) {
              RememberCancellation(*id);
            }
          }
          inbox_.Release(item.cost);
          continue;
        }
      }
    }
    pending_.push_back(std::move(item));
  }
}
bool Server::TakeCancellation(const Json& id) {
  Pull(false);
  auto key = id.Dump();
  if (!cancelled_.erase(key)) {
    return false;
  }
  std::erase(cancelled_order_, key);
  return true;
}
bool Server::ChangePending(const std::string& uri) const {
  for (const auto& item : pending_) {
    const auto* method = item.message.StringAt("method");
    if (!method || *method != "textDocument/didChange") {
      continue;
    }
    const auto* params = item.message.Get("params");
    const auto* document = params ? params->Get("textDocument") : nullptr;
    const auto* changed = document ? document->StringAt("uri") : nullptr;
    if (changed && *changed == uri) {
      return true;
    }
  }
  return false;
}
Json Server::Initialize(const Json& params) {
  bool offers_utf8 = false;
  if (const auto* capabilities = params.Get("capabilities")) {
    if (const auto* general = capabilities->Get("general")) {
      if (const auto* encodings = general->Get("positionEncodings")) {
        for (const auto& encoding : encodings->Items()) {
          offers_utf8 = offers_utf8 ||
                        (encoding.IsString() && encoding.Text() == "utf-8");
        }
      }
    }
  }
  utf8_ = offers_utf8;
  snippets_ = false;
  if (const auto* capabilities = params.Get("capabilities")) {
    const auto* document = capabilities->Get("textDocument");
    const auto* completion = document ? document->Get("completion") : nullptr;
    const auto* item = completion ? completion->Get("completionItem") : nullptr;
    const auto* support = item ? item->Get("snippetSupport") : nullptr;
    snippets_ = support && support->AsBoolean();
    const auto* client = capabilities->Get("workspace");
    const auto* watched =
        client ? client->Get("didChangeWatchedFiles") : nullptr;
    const auto* dynamic =
        watched ? watched->Get("dynamicRegistration") : nullptr;
    watch_files_ = dynamic && dynamic->AsBoolean();
    const auto* hints = client ? client->Get("inlayHint") : nullptr;
    const auto* refresh = hints ? hints->Get("refreshSupport") : nullptr;
    hint_refresh_ = refresh && refresh->AsBoolean();
    const auto* workspace_edit =
        client ? client->Get("workspaceEdit") : nullptr;
    const auto* versioned =
        workspace_edit ? workspace_edit->Get("documentChanges") : nullptr;
    document_changes_ = versioned && versioned->AsBoolean();
    const auto* published =
        document ? document->Get("publishDiagnostics") : nullptr;
    const auto* described =
        published ? published->Get("codeDescriptionSupport") : nullptr;
    code_descriptions_ = described && described->AsBoolean();
    const auto* related =
        published ? published->Get("relatedInformation") : nullptr;
    origin_locations_ = related && related->AsBoolean();
  }
  ApplyHintSettings(params.Get("initializationOptions"));
  if (const auto* name = TargetSetting(params.Get("initializationOptions"))) {
    if (const auto* selected =
            name->empty() ? &host_target() : find_target(*name)) {
      target_ = selected;
    } else {
      ShowMessage(1, "unknown Agni target profile '" + *name + "'; using '" +
                         target_->name + "'");
    }
  }
  testing_ = TestingSetting(params.Get("initializationOptions"));
  // D341: initializationOptions `agni.prewarm` overrides the default
  // (off when testing).
  {
    const auto* options = params.Get("initializationOptions");
    const auto* agni =
        options && options->IsObject() ? options->Get("agni") : nullptr;
    const Json* value = nullptr;
    if (options && options->IsObject()) {
      value = options->Get("agni.prewarm");
    }
    if (!value && agni && agni->IsObject()) {
      value = agni->Get("prewarm");
    }
    prewarm_ = value && value->IsBoolean() ? value->AsBoolean() : !testing_;
    // D343: test-only lower semantic token cap, agni.semanticTokenCap
    // in [1, max_semantic_tokens], read only with testing enabled.
    std::optional<int64_t> cap;
    if (testing_) {
      if (options && options->IsObject()) {
        cap = options->IntegerAt("agni.semanticTokenCap");
      }
      if (!cap && agni && agni->IsObject()) {
        cap = agni->IntegerAt("semanticTokenCap");
      }
    }
    semantic_token_cap_ =
        cap && *cap >= 1 && static_cast<uint64_t>(*cap) <= kMaxSemanticTokens
            ? static_cast<size_t>(*cap)
            : kMaxSemanticTokens;
  }
  SetFolders(params);
  initialized_ = true;
  auto sync =
      Json::Object()
          .Set("openClose", Json::Boolean(true))
          .Set("change", Json::Number(2))
          .Set("save", Json::Object().Set("includeText", Json::Boolean(false)));
  auto capabilities =
      Json::Object()
          .Set("positionEncoding", Json::String(utf8_ ? "utf-8" : "utf-16"))
          .Set("textDocumentSync", std::move(sync))
          .Set("hoverProvider", Json::Boolean(true))
          .Set("definitionProvider", Json::Boolean(true))
          .Set("typeDefinitionProvider", Json::Boolean(true))
          .Set("completionProvider",
               Json::Object()
                   .Set("triggerCharacters", Json::Array()
                                                 .Push(Json::String("."))
                                                 .Push(Json::String(":")))
                   .Set("resolveProvider", Json::Boolean(false)))
          .Set("signatureHelpProvider",
               Json::Object()
                   .Set("triggerCharacters", Json::Array()
                                                 .Push(Json::String("("))
                                                 .Push(Json::String(",")))
                   .Set("retriggerCharacters",
                        Json::Array().Push(Json::String(","))))
          .Set("foldingRangeProvider", Json::Boolean(true))
          .Set("selectionRangeProvider", Json::Boolean(true))
          .Set("documentSymbolProvider", Json::Boolean(true))
          .Set("documentFormattingProvider", Json::Boolean(true))
          .Set("documentRangeFormattingProvider", Json::Boolean(true))
          .Set("referencesProvider", Json::Boolean(true))
          .Set("documentHighlightProvider", Json::Boolean(true))
          .Set("workspaceSymbolProvider", Json::Boolean(true))
          .Set("renameProvider",
               Json::Object().Set("prepareProvider", Json::Boolean(true)))
          .Set("semanticTokensProvider",
               Json::Object()
                   .Set("legend", SemanticTokensLegend())
                   .Set("range", Json::Boolean(true))
                   .Set("full",
                        Json::Object().Set("delta", Json::Boolean(true))))
          .Set("inlayHintProvider",
               Json::Object().Set("resolveProvider", Json::Boolean(false)))
          .Set("callHierarchyProvider", Json::Boolean(true))
          .Set("codeActionProvider",
               Json::Object().Set("codeActionKinds",
                                  Json::Array().Push(Json::String("quickfix"))))
          .Set("workspace",
               Json::Object().Set(
                   "workspaceFolders",
                   Json::Object()
                       .Set("supported", Json::Boolean(true))
                       .Set("changeNotifications", Json::Boolean(true))));
  return Json::Object()
      .Set("capabilities", std::move(capabilities))
      .Set("serverInfo",
           Json::Object()
               .Set("name", Json::String("agni-lsp"))
               .Set("version", Json::String(CRUX_COMPILER_VERSION)));
}
namespace {
// What a request's params must hold before its handler runs (security: every
// method declares its schema here; positions are then read through
// LineIndex::offset, URIs through uri_path).
enum class ParamShape {
  kNone,       // anything (unused)
  kDocument,   // textDocument.uri: string
  kPosition,   // + position: {line, character}
  kRange,      // + range: {start, end} positions
  kPositions,  // + positions: [position], at most max_selection_positions
               // (D236)
  kQuery,      // query: string of at most max_workspace_query_bytes (no
               // textDocument)
  kRename,     // Position + newName: string of at most max_rename_name_bytes
  kItem,  // item: {uri: string, selectionRange: {start, end}} (no textDocument)
};
bool ValidPosition(const Json* position) {
  if (!position || !position->IsObject()) {
    return false;
  }
  for (const auto* key : {"line", "character"}) {
    const auto value = position->IntegerAt(key);
    if (!value || *value < 0 || *value > kMaxPositionValue) {
      return false;
    }
  }
  return true;
}
std::string ParamsProblem(ParamShape shape, const Json& params) {
  if (shape == ParamShape::kNone) {
    return {};
  }
  if (shape == ParamShape::kQuery) {
    const auto* query = params.StringAt("query");
    if (!query || query->size() > kMaxWorkspaceQueryBytes) {
      return "params.query must be a string of at most " +
             std::to_string(kMaxWorkspaceQueryBytes) + " bytes";
    }
    return {};
  }
  if (shape == ParamShape::kItem) {
    const auto* item = params.Get("item");
    const auto* range =
        item && item->IsObject() ? item->Get("selectionRange") : nullptr;
    if (!item || !item->IsObject() || !item->StringAt("uri") || !range ||
        !range->IsObject() || !ValidPosition(range->Get("start")) ||
        !ValidPosition(range->Get("end"))) {
      return "params.item must hold uri: string and selectionRange: {start, "
             "end}";
    }
    return {};
  }
  const auto* document = params.Get("textDocument");
  if (!document || !document->IsObject() || !document->StringAt("uri")) {
    return "params.textDocument.uri must be a string";
  }
  if ((shape == ParamShape::kPosition || shape == ParamShape::kRename) &&
      !ValidPosition(params.Get("position"))) {
    return "params.position must be {line, character} with integers 0 .. 2^31 "
           "- 1";
  }
  if (shape == ParamShape::kRename) {
    const auto* name = params.StringAt("newName");
    if (!name || name->size() > kMaxRenameNameBytes) {
      return "params.newName must be a string of at most " +
             std::to_string(kMaxRenameNameBytes) + " bytes";
    }
    return {};
  }
  if (shape == ParamShape::kPositions) {
    const auto* positions = params.Get("positions");
    if (!positions || !positions->IsArray() ||
        positions->Items().size() > kMaxSelectionPositions) {
      return "params.positions must be an array of at most " +
             std::to_string(kMaxSelectionPositions) + " positions";
    }
    for (const auto& position : positions->Items()) {
      if (!ValidPosition(&position)) {
        return "params.positions must hold {line, character} with integers 0 "
               ".. 2^31 - 1";
      }
    }
  }
  if (shape == ParamShape::kRange) {
    const auto* range = params.Get("range");
    if (!range || !range->IsObject() || !ValidPosition(range->Get("start")) ||
        !ValidPosition(range->Get("end"))) {
      return "params.range must be {start, end} positions with integers 0 .. "
             "2^31 - 1";
    }
  }
  return {};
}
// A method name echoed in an error, cut on a UTF-8 boundary.
std::string Echoed(const std::string& method) {
  if (method.size() <= kMaxEchoedMethodBytes) {
    return method;
  }
  size_t cut = kMaxEchoedMethodBytes;
  while (cut > 0 && (static_cast<unsigned char>(method[cut]) & 0xc0) == 0x80) {
    --cut;
  }
  return method.substr(0, cut) + "...";
}
// The first `budget` nodes of a DocumentSymbol tree in preorder; children of a
// kept node that do not fit are dropped.
Json FirstSymbols(const Json& symbols, size_t& budget) {
  auto kept = Json::Array();
  for (const auto& symbol : symbols.Items()) {
    if (budget == 0) {
      break;
    }
    --budget;
    auto copy = Json::Object();
    for (const auto& [key, value] : symbol.Members()) {
      copy.Set(key, key == "children" ? FirstSymbols(value, budget) : value);
    }
    kept.Push(std::move(copy));
  }
  return kept;
}
size_t CountSymbols(const Json& symbols) {
  size_t total = 0;
  for (const auto& symbol : symbols.Items()) {
    total += 1;
    if (const auto* children = symbol.Get("children");
        children && children->IsArray()) {
      total += CountSymbols(*children);
    }
  }
  return total;
}
}  // namespace

// One row per request method after the lifecycle (initialize / shutdown): its
// params schema, its response cap, and whether a refused document (over a
// bound) still answers.
struct Server::RequestSpec {
  std::string_view method;
  ParamShape params = ParamShape::kNone;
  size_t max_symbols =
      0;  // response cap on a DocumentSymbol tree; 0 = not a list
  bool answers_refused = false;  // false: a refused document answers null
  bool testing_only =
      false;  // D216: unknown (-32601) unless agni.testing was set
  Json (*document_handler)(Server&, Document&, const Json&) = nullptr;
  Json (*handler)(Server&, const Json&) = nullptr;  // no document
};
const std::vector<Server::RequestSpec>& Server::RequestTable() {
  static const std::vector<RequestSpec> kTable = {
      {.method = "textDocument/hover",
       .params = ParamShape::kPosition,
       .answers_refused = true,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.Hover(document, params);
           }},
      {.method = "textDocument/definition",
       .params = ParamShape::kPosition,
       .answers_refused = true,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.Definition(document, params);
           }},
      {.method = "textDocument/typeDefinition",
       .params = ParamShape::kPosition,
       .answers_refused = true,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.TypeDefinition(document, params);
           }},
      {.method = "textDocument/completion",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.Completion(document, params);
           }},
      {.method = "textDocument/signatureHelp",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.SignatureHelp(document, params);
           }},
      {.method = "textDocument/foldingRange",
       .params = ParamShape::kDocument,
       .document_handler =
           [](Server& server, Document& document, const Json&) {
             return server.FoldingRanges(document);
           }},
      {.method = "textDocument/selectionRange",
       .params = ParamShape::kPositions,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.SelectionRanges(document, params);
           }},
      {.method = "textDocument/documentSymbol",
       .params = ParamShape::kDocument,
       .max_symbols = kMaxDocumentSymbols,
       .document_handler =
           [](Server& server, Document& document, const Json&) {
             return server.DocumentSymbols(document);
           }},
      {.method = "textDocument/formatting",
       .params = ParamShape::kDocument,
       .document_handler =
           [](Server& server, Document& document, const Json&) {
             return server.Formatting(document);
           }},
      {.method = "textDocument/rangeFormatting",
       .params = ParamShape::kRange,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.RangeFormatting(document, params);
           }},
      {.method = "textDocument/references",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.References(document, params);
           }},
      {.method = "textDocument/documentHighlight",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.DocumentHighlight(document, params);
           }},
      {.method = "textDocument/prepareRename",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.PrepareRename(document, params);
           }},
      {.method = "textDocument/rename",
       .params = ParamShape::kRename,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.Rename(document, params);
           }},
      {.method = "textDocument/semanticTokens/full",
       .params = ParamShape::kDocument,
       .document_handler =
           [](Server& server, Document& document, const Json&) {
             return server.SemanticTokensFull(document);
           }},
      {.method = "textDocument/semanticTokens/full/delta",
       .params = ParamShape::kDocument,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.SemanticTokensDelta(document, params);
           }},
      {.method = "textDocument/semanticTokens/range",
       .params = ParamShape::kRange,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.SemanticTokensRange(document, params);
           }},
      {.method = "textDocument/inlayHint",
       .params = ParamShape::kRange,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.InlayHints(document, params);
           }},
      {.method = "textDocument/codeAction",
       .params = ParamShape::kRange,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.CodeActions(document, params);
           }},
      {.method = "textDocument/prepareCallHierarchy",
       .params = ParamShape::kPosition,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.PrepareCallHierarchy(document, params);
           }},
      {.method = "callHierarchy/incomingCalls",
       .params = ParamShape::kItem,
       .handler =
           [](Server& server, const Json& params) {
             return server.CallHierarchy(params, true);
           }},
      {.method = "callHierarchy/outgoingCalls",
       .params = ParamShape::kItem,
       .handler =
           [](Server& server, const Json& params) {
             return server.CallHierarchy(params, false);
           }},
      {.method = "workspace/symbol",
       .params = ParamShape::kQuery,
       .handler =
           [](Server& server, const Json& params) {
             return server.WorkspaceSymbols(params);
           }},
      {.method = "agni/stats",
       .testing_only = true,
       .handler =
           [](Server& server, const Json& params) {
             return server.StatsResult(params);
           }},
      {.method = "agni/dumpAnalysis",
       .params = ParamShape::kDocument,
       .testing_only = true,
       .document_handler =
           [](Server& server, Document& document, const Json& params) {
             return server.DumpAnalysis(document, params);
           }},
  };
  return kTable;
}
Json Server::Capped(const RequestSpec& spec, Json result) {
  if (!spec.max_symbols || !result.IsArray()) {
    return result;
  }
  const auto total = CountSymbols(result);
  if (total <= spec.max_symbols) {
    return result;
  }
  size_t budget = spec.max_symbols;
  ++stats_.truncated_responses;
  ShowMessage(2, std::string(spec.method) + ": " + std::to_string(total) +
                     " results, showing the first " +
                     std::to_string(spec.max_symbols));
  return FirstSymbols(result, budget);
}
Json Server::StatsResult(const Json&) {
  auto requests = Json::Object();
  for (const auto& [method, count] : stats_.requests) {
    requests.Set(method, Json::Number(count));
  }
  size_t analyzed = 0;
  for (const auto& [key, document] : documents_) {
    analyzed += document.analysis ? 1 : 0;
  }
  auto fallbacks = Json::Object();
  for (const auto& [reason, count] : stats_.fallbacks) {
    fallbacks.Set(reason, Json::Number(count));
  }
  int64_t manual_walks = 0;
  {
    const std::lock_guard guard(manual_lock_);
    manual_walks = manual_lookups_;
  }
  auto probe_fallbacks = Json::Object();
  for (const auto& [reason, count] : stats_.probe_fallbacks) {
    probe_fallbacks.Set(reason, Json::Number(count));
  }
  return Json::Object()
      .Set("finished_analyses", Json::Number(stats_.finished_analyses))
      .Set("full_analyses", Json::Number(stats_.full_analyses))
      .Set("incremental_analyses", Json::Number(stats_.incremental_analyses))
      .Set("units_rechecked", Json::Number(stats_.units_rechecked))
      .Set("fallbacks", std::move(fallbacks))
      .Set("interned_type_name_bytes",
           Json::Number(stats_.interned_type_name_bytes))
      .Set("analyses_started", Json::Number(stats_.analyses_started))
      .Set("cancelled_analyses", Json::Number(stats_.cancelled_analyses))
      .Set("superseded_analyses", Json::Number(stats_.superseded_analyses))
      .Set("project_resolutions", Json::Number(ProjectResolutions()))
      .Set("manual_lookups", Json::Number(manual_walks))
      .Set("analysis_holds", Json::Number(AnalysisHolds()))
      .Set("analyzing", Json::Boolean(in_flight_.has_value()))
      .Set("position_indexes", Json::Number(stats_.position_indexes))
      .Set("hint_references", Json::Number(stats_.hint_references))
      .Set("truncated_responses", Json::Number(stats_.truncated_responses))
      .Set("probe_analyses", Json::Number(stats_.probe_analyses))
      .Set("probe_hits", Json::Number(stats_.probe_hits))
      .Set("probe_rechecks", Json::Number(stats_.probe_rechecks))
      .Set("probe_body_rechecks", Json::Number(stats_.probe_body_rechecks))
      .Set("probe_disk_trusted", Json::Number(stats_.probe_disk_trusted))
      .Set("probe_fallbacks", std::move(probe_fallbacks))
      .Set("prewarms", Json::Number(stats_.prewarms))
      .Set("prewarms_kept", Json::Number(stats_.prewarms_kept))
      .Set("prewarms_cancelled", Json::Number(stats_.prewarms_cancelled))
      .Set("workspace_builds", Json::Number(stats_.workspace_builds))
      .Set("cancelled_workspace_builds",
           Json::Number(stats_.cancelled_workspace_builds))
      .Set("workspace_holds", Json::Number(stats_.workspace_holds))
      .Set("workspace_programs", Json::Number(stats_.workspace_programs))
      .Set("workspace_files", Json::Number(stats_.workspace_files))
      .Set("workspace_fresh", Json::Boolean(WorkspaceFresh()))
      .Set("requests", std::move(requests))
      .Set("open_documents",
           Json::Number(static_cast<int64_t>(documents_.size())))
      .Set("analyzed_documents", Json::Number(static_cast<int64_t>(analyzed)))
      .Set("open_bytes", Json::Number(static_cast<int64_t>(OpenBytes())));
}
void Server::Request(const Json& id, const std::string& method,
                     const Json& params) {
  if (method == "initialize") {
    if (initialized_) {
      Send(ErrorResponse(id, kInvalidRequest, "server is already initialized"));
      return;
    }
    Send(ResultResponse(id, Initialize(params)));
    return;
  }
  if (!initialized_) {
    Send(ErrorResponse(id, kServerNotInitialized, "server is not initialized"));
    return;
  }
  if (shutting_down_) {
    Send(ErrorResponse(id, kInvalidRequest, "server is shutting down"));
    return;
  }
  if (method == "shutdown") {
    shutting_down_ = true;
    Send(ResultResponse(id, Json{}));
    return;
  }
  const auto& table = RequestTable();
  const auto spec =
      std::find_if(table.begin(), table.end(), [&](const RequestSpec& entry) {
        return entry.method == method && (!entry.testing_only || testing_);
      });
  // A cancellation that arrived meanwhile wins over an error reply too; never
  // send both.
  const auto reply_error = [&](int code, const std::string& message) {
    if (TakeCancellation(id)) {
      Send(ErrorResponse(id, kRequestCancelled, "request cancelled"));
      return;
    }
    Send(ErrorResponse(id, code, message));
  };
  if (spec == table.end()) {
    reply_error(kMethodNotFound, "unsupported request: " + Echoed(method));
    return;
  }
  if (const auto problem = ParamsProblem(spec->params, params);
      !problem.empty()) {
    reply_error(kInvalidParams, problem);
    return;
  }
  Json result;
  failure_.reset();
  if (spec->handler) {
    ++stats_.requests[method];  // dispatched requests only
    serving_ = &id;             // workspace/symbol may wait for the index
    try {
      result = spec->handler(*this, params);
    } catch (
        const Interrupted&) {  // NOLINT(bugprone-empty-catch): answered below
    } catch (...) {
      serving_ = nullptr;
      throw;
    }
    serving_ = nullptr;
  } else {
    auto* document = find(&params);
    if (!document) {
      reply_error(kInvalidParams, "textDocument is not open");
      return;
    }
    ++stats_.requests[method];
    // D237: spelled by the document's own plan; current() rebinds after a
    // re-analysis.
    const PackageSpellingScope spelling(
        document->analysis ? document->analysis->spellings : nullptr);
    if (document->refused.empty() || spec->answers_refused) {
      // D212: waits for the worker inside the handler can be cancelled by this
      // id.
      serving_ = &id;
      try {
        result =
            Capped(*spec, spec->document_handler(*this, *document, params));
      } catch (
          const Interrupted&) {  // NOLINT(bugprone-empty-catch): answered below
      } catch (...) {
        serving_ = nullptr;
        throw;
      }
      serving_ = nullptr;
    }
  }
  // A cancellation that arrived during the work still wins; never send both.
  if (TakeCancellation(id)) {
    Send(ErrorResponse(id, kRequestCancelled, "request cancelled"));
    return;
  }
  if (failure_) {
    auto [code, message] = std::move(*failure_);
    failure_.reset();
    Send(ErrorResponse(id, code, message));
    return;
  }
  Send(ResultResponse(id, std::move(result)));
}
void Server::Notify(const std::string& method, const Json& params) {
  if (method == "exit") {
    exit_code_ = shutting_down_ ? 0 : 1;
    return;
  }
  if (!initialized_ || shutting_down_) {
    return;
  }
  if (method == "textDocument/didOpen") {
    DidOpen(params);
  } else if (method == "textDocument/didChange") {
    DidChange(params);
  } else if (method == "textDocument/didClose") {
    DidClose(params);
  } else if (method == "textDocument/didSave") {
    // A save is the fallback for clients without file watchers (D239): resolve
    // again.
    ForgetProjectContexts();
    ForgetBases();  // D241: the saved file's importers' stamps may predate the
                    // write
    MarkAllStale();
  } else if (method == "workspace/didChangeConfiguration") {
    DidChangeConfiguration(params);
  } else if (method == "workspace/didChangeWatchedFiles") {
    DidChangeWatchedFiles(params);
  } else if (method == "workspace/didChangeWorkspaceFolders") {
    DidChangeWorkspaceFolders(params);
  } else if (method == "initialized") {
    RegisterWatchers();
  }
  // `initialized`, `$/` notifications and unknown notifications need no action.
}
void Server::Dispatch(Pending& item) {
  if (item.eof) {
    exit_code_ = shutting_down_ ? 0 : 1;
    return;
  }
  if (!item.fatal.empty()) {
    Log("protocol error: " + item.fatal + "; exiting");
    exit_code_ = kExitProtocolError;
    return;
  }
  if (!item.error.empty()) {
    Send(ErrorResponse(Json{}, kParseError, "invalid JSON: " + item.error));
    return;
  }
  const auto& message = item.message;
  const auto* method = message.IsObject() ? message.Get("method") : nullptr;
  const auto* id = message.IsObject() ? message.Get("id") : nullptr;
  if (id && !id->IsString() && !id->Integer()) {
    Send(ErrorResponse(Json{}, kInvalidRequest,
                       "request id must be an integer or string"));
    return;
  }
  if (!method || !method->IsString()) {
    if (!id || !message.IsObject()) {
      Send(ErrorResponse(Json{}, kInvalidRequest,
                         "message is not a JSON-RPC request"));
    }
    return;  // responses to server requests are not expected; ignore them
  }
  static const Json kEmpty = Json::Object();
  const auto* params = message.Get("params");
  const auto& arguments = params && params->IsObject() ? *params : kEmpty;
  if (!id) {
    Notify(method->Text(), arguments);
    return;
  }
  if (TakeCancellation(*id)) {
    Send(ErrorResponse(*id, kRequestCancelled, "request cancelled"));
    return;
  }
  Request(*id, method->Text(), arguments);
}
int Server::Run() {
  while (!exit_code_) {
    Pull(false);
    if (Collect()) {
      continue;
    }
    if (pending_.empty()) {
      // Background analysis (D212): one job at a time, own edits first,
      // dependents after their debounce; the wait ends at a frame, a finished
      // job or that debounce.
      std::optional<std::chrono::steady_clock::time_point> deadline;
      if (initialized_ && !shutting_down_ && !in_flight_) {
        const auto now = std::chrono::steady_clock::now();
        if (auto* document = NextStale(now, deadline)) {
          Submit(*document);
          continue;
        }
        // Then the active document's probe base (D341): its first completion's.
        bool backed_off = false;
        if (SubmitPrewarm(now, deadline, backed_off)) {
          continue;
        }
        // Then the workspace index (D246), once documents are analyzed; a
        // backed-off prewarm holds it (D345): the requests that backed it off
        // would cancel it too.
        if (WorkspaceDue(now, deadline)) {
          if (!backed_off) {
            SubmitWorkspace(true);
            continue;
          }
          ++stats_.workspace_holds;
        }
      }
      Pull(true, deadline);
      continue;
    }
    auto item = std::move(pending_.front());
    pending_.pop_front();
    try {
      Dispatch(item);
    } catch (const std::exception& error) {
      Log(std::string("internal error: ") + error.what());
      if (transport_hooks.internal_error) {
        transport_hooks.internal_error(error.what());
      }
      const auto* id =
          item.message.IsObject() ? item.message.Get("id") : nullptr;
      if (id && item.message.Get("method")) {
        Send(ErrorResponse(*id, -32603,
                           std::string("internal error: ") + error.what()));
      }
    }
    inbox_.Release(item.cost);
  }
  return *exit_code_;
}
int RunLanguageServer(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument = argv[i];
    if (argument != "--stdio") {
      const auto cli = tool_name;
      std::fprintf(
          stderr,
          "%.*s lsp: unsupported option '%s'; usage: %.*s lsp [--stdio]\n",
          static_cast<int>(cli.size()), cli.data(), argv[i],
          static_cast<int>(cli.size()), cli.data());
      return 1;
    }
  }
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  set_error_limit(kMaxDocumentErrors);
  Inbox inbox;
  std::thread reader(ReadMessages, std::ref(inbox));
  reader.detach();
  int code = 1;
  try {
    code = Server(inbox).Run();
  } catch (const std::exception& error) {
    Log(std::string("fatal error: ") + error.what());
  }
  std::fflush(stdout);
  std::fflush(stderr);
  // The reader may still block on stdin; leave without joining or running
  // destructors.
  std::_Exit(code);
}
}  // namespace crux::lsp
