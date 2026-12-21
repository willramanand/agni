// textDocument/codeAction (history.md#editor-tooling-r3 R3c.6, D215, D253):
// quick fixes computed in the server from the document's own analysis (its
// diagnostics, syntax tree and resolution index) plus the workspace index; the
// client's `context.diagnostics` are never read (Security).
//   - E0310 fill the missing enum match arms;
//   - E0100 import the pub symbol, one action per workspace candidate;
//   - E0104 `let` -> `var` on the binding the immutable place names;
//   - E0212 source contract choices for ambiguous returned borrows;
//   - reviewed edits from the compiler, including consuming arguments;
//   - E0301 `discard` an unhandled Result statement, or propagate with `try` in
//   a `fails` fn;
//   - E0111 make the private declaration `pub` (only inside the workspace roots
//   / open files);
//   - E0108 `return` stub, E0101 start rename, E0110 import the module;
//   - E0102 numeric `as` (D278), `ok(...)`/`err(...)` Result wrap,
//   `&`/`&mut`/`*` ref/deref;
//   - E0412 `fn` / `type` / `const` requirement stubs on list and statement
//   conformances;
//   - E0830 / E0601 wrap enclosing statement in `unsafe { ... }`;
//   - E0311 remove the unreachable / duplicate arm, E0006 close the block
//   comment at EOF (D346);
//   - lint & doc warnings: W0920 range `for`, W0921 redundant cast, W0922
//   unused import,
//     W0701 `///` -> `//`, W0703 / W0707 / E0702 remove the tag (D377).
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "import_insertion.hpp"
#include "lsp/ActionsInternal.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ReviewedEdit.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;

std::optional<std::string> ImportModulePath(const std::string& module,
                                            bool package_entry) {
  auto path = DisplayName(module);
  // A package this plan can only spell by an internal label is not importable.
  if (path.find_first_of("#@") != std::string::npos) {
    return std::nullopt;
  }
  // Another package's entry module is imported by the package name alone.
  if (const auto last = path.rfind("::");
      package_entry && last != std::string::npos) {
    path.erase(last);
  }
  return path;
}

ImportInsertion FindImportInsertion(
    const std::string& text,
    const std::vector<std::pair<std::string, Span>>& imports) {
  size_t last = 0;
  for (const auto& [path, where] : imports) {
    (void)path;
    last = std::max(last, where.m_End);
  }
  return import_position(text, last);
}

Json Server::CodeActions(Document& document, const Json& params) {
  auto* analysis = Current(document);
  // A syntax error (E0006) leaves no program: its text-only fixes still apply.
  if (!analysis || !analysis->source) {
    return Json::Array();
  }
  const auto& source = *analysis->source;
  const auto& text = source.m_Text;
  const LineIndex lines(text);
  const auto* range = params.Get("range");
  const auto from = lines.Offset(range->Get("start"), utf8_);
  const auto to = lines.Offset(range->Get("end"), utf8_);
  auto actions = Json::Array();
  if (!from || !to || *to < *from) {
    return actions;
  }
  std::optional<TextScan> scan;  // lazily, once per request
  const Unit* root = nullptr;
  if (analysis->program) {
    for (const auto& unit : analysis->program->m_Units) {
      if (unit->m_Source->m_Path == source.m_Path) {
        root = unit.get();
      }
    }
  }
  // One single-file edit: open documents carry their version (as rename does).
  const auto action = [&](std::string title, const std::string& path,
                          const std::string& file_text,
                          std::vector<std::pair<Span, std::string>> edits,
                          bool preferred) {
    const auto key = PathKey(fs::path(path));
    auto uri = PathUri(fs::path(path));
    Json version;
    if (auto open = documents_.find(key); open != documents_.end()) {
      uri = open->second.uri;
      version = Json::Number(open->second.version);
    }
    const LineIndex file_lines(file_text);
    auto list = Json::Array();
    for (auto& [span, replacement] : edits) {
      list.Push(Json::Object()
                    .Set("range", file_lines.Range(span, utf8_))
                    .Set("newText", Json::String(std::move(replacement))));
    }
    // A client without workspaceEdit.documentChanges gets the unversioned
    // `changes` map (uri -> edits), as rename answers (D346, D355).
    Json edit;
    if (document_changes_) {
      auto change =
          Json::Object()
              .Set("textDocument", Json::Object()
                                       .Set("uri", Json::String(std::move(uri)))
                                       .Set("version", std::move(version)))
              .Set("edits", std::move(list));
      edit = Json::Object().Set("documentChanges",
                                Json::Array().Push(std::move(change)));
    } else {
      edit = Json::Object().Set(
          "changes", Json::Object().Set(std::move(uri), std::move(list)));
    }
    auto item = Json::Object()
                    .Set("title", Json::String(std::move(title)))
                    .Set("kind", Json::String("quickfix"))
                    .Set("edit", std::move(edit));
    if (preferred) {
      item.Set("isPreferred", Json::Boolean(true));
    }
    actions.Push(std::move(item));
  };
  // A quick fix that is a client command (no edit).
  const auto action_command = [&](std::string title, std::string command) {
    actions.Push(
        Json::Object()
            .Set("title", Json::String(title))
            .Set("kind", Json::String("quickfix"))
            .Set("command",
                 Json::Object()
                     .Set("title", Json::String(std::move(title)))
                     .Set("command", Json::String(std::move(command)))));
  };
  const ActionSink sink{
      action,
      action_command,
      [&] { return CurrentWorkspace(); },
      [&](const std::string& key, const std::string& unit_text) {
        if (!Editable(key)) {
          return false;
        }
        if (const auto open = documents_.find(key);
            open != documents_.end() &&
            (open->second.text != unit_text || !open->second.refused.empty())) {
          return false;
        }
        return true;
      },
      [&](size_t offset) { return ResolveAt(*analysis, offset); },
  };
  ReviewedEdits reviewed(source.m_Path, document.text);
  for (const auto& diagnostic : source.m_Diagnostics) {
    if (diagnostic.m_Location &&
        PathKey(diagnostic.m_Location->m_File) != PathKey(source.m_Path)) {
      continue;  // another module's error: its own document offers the fix
    }
    const auto span = diagnostic.m_Span;
    if (span.m_End < *from || span.m_Start > *to || span.m_End > text.size()) {
      continue;
    }
    const ReviewedFix* facade = nullptr;
    if (diagnostic.m_Facts && !diagnostic.m_Facts->m_Reviews.empty()) {
      for (const auto& fix : diagnostic.m_Facts->m_Reviews) {
        if (reviewed.Matches(fix)) {
          action(fix.m_Title, fix.m_File, text, fix.m_Edits, false);
          if (diagnostic.m_Code == "E0100") {
            facade = &fix;
          }
        }
      }
      if (!facade) {
        continue;
      }
    }
    EmitDiagnosticQuickFix(sink, *analysis, document, root, diagnostic, facade,
                           scan);
    if (interrupted_) {
      return {};
    }
  }
  EmitWarningActions(sink, *analysis, *from, *to);
  if (interrupted_) {
    return {};
  }
  if (root) {
    EmitReceiverViewActions(sink, *analysis, *root, *from, *to);
  }
  return actions;
}

}  // namespace Agni::lsp
