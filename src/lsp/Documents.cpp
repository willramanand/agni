// Documents and analysis: the document-sync notifications and analysis dump.
#include "lsp/Documents.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Worker.hpp"
#include "model/Display.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;

void Server::DidOpen(const Json& params) {
  const auto* document = params.Get("textDocument");
  const auto* uri = document ? document->StringAt("uri") : nullptr;
  const auto* text = document ? document->StringAt("text") : nullptr;
  const auto version = document ? document->IntegerAt("version") : std::nullopt;
  if (!uri || !text || !version) {
    Log("didOpen ignored: invalid parameters");
    return;
  }
  auto path = UriPath(*uri);
  if (!path) {
    ShowMessage(2, "Agni analysis supports file: URIs only: " + *uri);
    return;
  }
  auto key = PathKey(*path);
  if (!documents_.contains(key) && documents_.size() >= kMaxOpenDocuments) {
    ShowMessage(1, "Agni language server: open-document limit of " +
                       std::to_string(kMaxOpenDocuments) + " reached; " + *uri +
                       " is not analyzed");
    return;
  }
  auto& stored = documents_[key];
  stored = Document{};
  stored.uri = *uri;
  stored.key = key;
  stored.path = NormalizeProjectPath(*path);
  stored.version = *version;
  Invalidate(stored, true);
  if (text->size() > kMaxDocumentBytes) {
    Refuse(stored,
           "document exceeds the 4 MiB analysis limit; editor features are "
           "disabled for it");
  } else if (OpenBytes() + text->size() > kMaxOpenBytes) {
    Refuse(stored,
           "open documents exceed the 64 MiB total limit; editor features are "
           "disabled for this document");
  } else {
    stored.text = *text;
  }
  MarkDependentsStale(key);
}

void Server::DidChange(const Json& params) {
  auto* document = find(&params);
  const auto* identifier = params.Get("textDocument");
  const auto version =
      identifier ? identifier->IntegerAt("version") : std::nullopt;
  const auto* changes = params.Get("contentChanges");
  if (!document || !version || !changes || !changes->IsArray()) {
    Log("didChange ignored: unknown document or invalid parameters");
    return;
  }
  if (*version <= document->version) {
    Log("didChange ignored: version " + std::to_string(*version) +
        " is not newer than " + std::to_string(document->version));
    return;
  }
  document->version = *version;
  Invalidate(*document, true);
  document->TextChanged();
  if (changes->Items().size() > kMaxContentChanges) {
    Refuse(*document,
           "a change carried more than 1024 edits; reopen the document");
    return;
  }
  for (const auto& change : changes->Items()) {
    const auto* text = change.StringAt("text");
    if (!text) {
      Refuse(*document, "invalid content change; reopen the document");
      return;
    }
    const auto* range = change.Get("range");
    if (!range) {
      if (text->size() > kMaxDocumentBytes) {
        Refuse(*document,
               "document exceeds the 4 MiB analysis limit; editor "
               "features are disabled for it");
        return;
      }
      document->refused.clear();
      document->text = *text;
      continue;
    }
    if (!document->refused.empty()) {
      continue;  // incremental edits cannot restore a discarded state
    }
    const LineIndex lines(document->text);
    auto start = lines.Offset(range->Get("start"), utf8_);
    auto end = lines.Offset(range->Get("end"), utf8_);
    if (!start || !end || *start > *end) {
      Refuse(*document, "invalid content change range; reopen the document");
      return;
    }
    if (document->text.size() - (*end - *start) + text->size() >
        kMaxDocumentBytes) {
      Refuse(*document,
             "document exceeds the 4 MiB analysis limit; editor features "
             "are disabled for it");
      return;
    }
    document->text.replace(*start, *end - *start, *text);
  }
  if (document->refused.empty() && OpenBytes() > kMaxOpenBytes) {
    Refuse(*document, "open documents exceed the 64 MiB total limit");
  }
  MarkDependentsStale(document->key);
}

void Server::DidClose(const Json& params) {
  auto* document = find(&params);
  if (!document) {
    return;
  }
  const auto uri = document->uri;
  const auto key = document->key;
  Invalidate(
      *document,
      true);  // a running analysis of it stops; its result finds no document
  documents_.erase(key);
  // D342: the open document active most recently takes over the prewarm.
  active_key_.clear();
  uint64_t latest = 0;
  for (const auto& [other_key, other] : documents_) {
    if (other.active_tick >= latest) {
      latest = other.active_tick;
      active_key_ = other_key;
    }
  }
  MarkDependentsStale(key);
  Send(Notification("textDocument/publishDiagnostics",
                    Json::Object()
                        .Set("uri", Json::String(uri))
                        .Set("diagnostics", Json::Array())));
}

void Server::DidChangeConfiguration(const Json& params) {
  // Hint switches the settings name apply at once; the client re-asks when it
  // supports it.
  if (ApplyHintSettings(params.Get("settings")) && hint_refresh_) {
    Send(Json::Object()
             .Set("jsonrpc", Json::String("2.0"))
             .Set("id", Json::String("agni-inlay-hint-refresh-" +
                                     std::to_string(++hint_refreshes_)))
             .Set("method", Json::String("workspace/inlayHint/refresh")));
  }
  // Settings without a target keep the current one; an empty target selects the
  // host.
  const auto* name = TargetSetting(params.Get("settings"));
  if (!name) {
    return;
  }
  const auto* selected = name->empty() ? &host_target() : find_target(*name);
  if (!selected) {
    ShowMessage(1, "unknown Agni target profile '" + *name + "'; keeping '" +
                       target_->name + "'");
    return;
  }
  if (selected != target_) {
    target_ = selected;
    MarkAllStale();
  }
}

// Files changed on disk (D239). A `.agni` file restales the documents that read
// it (an open document's own text stays authoritative) and keeps the project
// contexts: resolution reads no source contents (the entries it checks for are
// stamped). Anything else (a manifest, a lock) can change every project
// context, so the contexts are resolved again on next use and every document
// goes stale, as for more than max_watched_changes changes or a malformed list.
// The manual chapter (docs/manual/13-diagnostics.md, watched for its D264
// links) changing only drops the manual lookups and republishes; any
// non-`.agni` event drops them too (D357).
void Server::DidChangeWatchedFiles(const Json& params) {
  const auto* changes = params.Get("changes");
  if (!changes || !changes->IsArray() ||
      changes->Items().size() > kMaxWatchedChanges) {
    ForgetManualUris();
    ForgetProjectContexts();
    ForgetBases();
    MarkAllStale();
    return;
  }
  bool manual = false;
  for (const auto& change : changes->Items()) {
    const auto* uri = change.IsObject() ? change.StringAt("uri") : nullptr;
    const auto path = uri ? UriPath(*uri) : std::nullopt;
    if (!path) {
      continue;
    }
    // Only docs/manual/13-diagnostics.md is the chapter (D360); a same-named
    // file elsewhere is any other non-source change. D364: compared ignoring
    // ASCII case (a Windows client may report `Docs\Manual\...`).
    const auto same = [](const fs::path& part, std::string_view want) {
      const auto text = part.string();
      return text.size() == want.size() &&
             std::equal(
                 text.begin(), text.end(), want.begin(), [](char a, char b) {
                   return std::tolower(static_cast<unsigned char>(a)) == b;
                 });
    };
    if (same(path->filename(), "13-diagnostics.md") &&
        same(path->parent_path().filename(), "manual") &&
        same(path->parent_path().parent_path().filename(), "docs")) {
      manual = true;
      continue;
    }
    if (same(path->filename(), "agni-fmt.toml")) {
      continue;  // Formatting reads the nearest settings on each request.
    }
    if (same(path->filename(), "agni-lint.toml")) {
      MarkAllStale();  // The graph and lockfile did not change.
      continue;
    }
    if (path->extension() != ".agni") {
      ForgetManualUris();
      ForgetProjectContexts();
      ForgetBases();
      MarkAllStale();
      return;
    }
    MarkDependentsStale(PathKey(*path), true);
  }
  if (manual) {
    ForgetManualUris();
    MarkAllStale();  // republish every document with its new links
  }
}

// Asks a client that supports it to report changes of sources, manifests and
// locks.
void Server::RegisterWatchers() {
  if (!watch_files_) {
    return;
  }
  auto watchers = Json::Array();
  for (const auto* pattern :
       {"**/*.agni", "**/agni.toml", "**/agni.lock", "**/agni-lint.toml",
        "**/agni-fmt.toml", "**/docs/manual/13-diagnostics.md"}) {
    watchers.Push(Json::Object().Set("globPattern", Json::String(pattern)));
  }
  auto registration =
      Json::Object()
          .Set("id", Json::String("agni-watched-files"))
          .Set("method", Json::String("workspace/didChangeWatchedFiles"))
          .Set("registerOptions",
               Json::Object().Set("watchers", std::move(watchers)));
  Send(Json::Object()
           .Set("jsonrpc", Json::String("2.0"))
           .Set("id", Json::String("agni-register-watchers"))
           .Set("method", Json::String("client/registerCapability"))
           .Set("params", Json::Object().Set(
                              "registrations",
                              Json::Array().Push(std::move(registration)))));
}

// Everything a later request can observe of one analysis, ordered so that an
// incremental and a full analysis of the same text compare equal (D244). Shapes
// are compared by name and spellings: their creator unit may differ when the
// spellings agree (D242).
Json Server::DumpAnalysis(Document& document, const Json& params) {
  std::shared_ptr<Analysis> analysis;
  const auto* full = params.Get("full");
  if (full && full->AsBoolean()) {
    if (!document.refused.empty()) {
      return Json{};
    }
    const auto expected_generation = document.generation;
    MakeRoom(document);
    if (interrupted_) {
      return Json{};
    }
    auto job = JobFor(document, document.SharedText(), false);
    job.base.reset();  // detached: never a recheck, never installed
                       // (InFlight::probing)
    const auto ticket = job.ticket;
    in_flight_ = InFlight{ticket, document.key, expected_generation,
                          true,   false,        job.cancel};
    worker_.Submit(std::move(job));
    analysis = Await(ticket);
    if (analysis) {
      analysis->generation = expected_generation;
    }
  } else if (Current(document)) {
    analysis = document.analysis;
  }
  if (!analysis) {
    return Json{};
  }
  const PackageSpellingScope spelling(analysis->spellings);
  const auto span = [](Span at) {
    return std::to_string(at.m_Start) + '-' + std::to_string(at.m_End);
  };
  const auto sorted = [](std::vector<std::string> lines) {
    std::sort(lines.begin(), lines.end());
    auto out = Json::Array();
    for (auto& line : lines) {
      out.Push(Json::String(std::move(line)));
    }
    return out;
  };
  auto state = Json::Object();
  state.Set("version", Json::Number(analysis->version))
      .Set("complete", Json::Boolean(analysis->complete))
      .Set("diagnostics", Diagnostics(*analysis));
  std::vector<std::string> raw, references, imports;
  for (const auto& diagnostic : analysis->source->m_Diagnostics) {
    raw.push_back(diagnostic.m_Code + ' ' + span(diagnostic.m_Span) + ' ' +
                  diagnostic.m_Message);
  }
  for (const auto& reference : analysis->index.m_References) {
    references.push_back(std::to_string(static_cast<int>(reference.m_Kind)) + '|' + reference.m_File +
                         '|' + span(reference.m_Span) + '|' + reference.m_Target +
                         '|' + span(reference.m_Declaration) + '|' +
                         reference.m_Detail);
  }
  for (const auto& [path, at] : analysis->imports) {
    imports.push_back(path + ' ' + span(at));
  }
  auto raw_json = Json::Array();  // report order matters (D202)
  for (auto& line : raw) {
    raw_json.Push(Json::String(std::move(line)));
  }
  state.Set("raw_diagnostics", std::move(raw_json))
      .Set("references", sorted(std::move(references)))
      .Set("imports", sorted(std::move(imports)));
  if (analysis->program && !analysis->program->m_Units.empty()) {
    const auto& program = *analysis->program;
    std::vector<std::string> units, nominal, layouts, functions, inactive;
    for (const auto& unit : program.m_Units) {
      units.push_back(unit->m_Source->m_Path + ' ' + unit->m_Module.m_Name);
    }
    std::set<const Enumeration*> shapes;
    for (const auto& shape : program.m_ResultShapes) {
      shapes.insert(shape.get());
    }
    if (program.m_Structures) {
      for (const auto& [key, structure] : *program.m_Structures) {
        nominal.push_back("struct " + key + ' ' + structure->m_ModuleName);
      }
    }
    if (program.m_Enumerations) {
      for (const auto& [key, enumeration] : *program.m_Enumerations) {
        nominal.push_back(shapes.contains(enumeration)
                              ? "shape " + key + ' ' +
                                    DisplayType(enumeration->m_Type)
                              : "enum " + key + ' ' + enumeration->m_ModuleName);
      }
    }
    if (program.m_NominalLayouts) {
      for (const auto& [key, layout] : *program.m_NominalLayouts) {
        layouts.push_back(key + ' ' + std::to_string(layout.m_Size) + ' ' +
                          std::to_string(layout.m_Align));
      }
    }
    const auto& root = *program.m_Units[0];
    for (const auto& function : root.m_Module.m_Functions) {
      std::string bits;
      for (const bool replaces : function.m_ReplacesParameters) {
        bits += replaces ? '1' : '0';
      }
      functions.push_back(DisplayFunction(function) + " replaces=" + bits);
    }
    for (const auto& at : root.m_InactiveSpans) {
      inactive.push_back(span(at));
    }
    auto units_json = Json::Array();  // load order is part of the state
    for (auto& unit : units) {
      units_json.Push(Json::String(std::move(unit)));
    }
    state.Set("units", std::move(units_json))
        .Set("nominal", sorted(std::move(nominal)))
        .Set("layouts", sorted(std::move(layouts)))
        .Set("functions", sorted(std::move(functions)))
        .Set("inactive", sorted(std::move(inactive)))
        .Set(
            "alias_result_positions",
            Json::Number(static_cast<int64_t>(program.m_AliasResultPositions)));
  }
  return Json::Object()
      .Set("state", std::move(state))
      .Set("document_version", Json::Number(analysis->version))
      .Set("generation",
           Json::Number(static_cast<int64_t>(analysis->generation)))
      .Set("incremental", Json::Boolean(analysis->incremental))
      .Set("units_checked",
           Json::Number(static_cast<int64_t>(analysis->units_checked)))
      .Set("fallback", Json::String(analysis->fallback));
}

}  // namespace Agni::lsp
