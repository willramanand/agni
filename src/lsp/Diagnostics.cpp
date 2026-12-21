// Diagnostics: compiler diagnostics as LSP publishDiagnostics.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "diagnostic_index.hpp"
#include "diagnostic_related.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lsp/Documents.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Transport.hpp"
#include "lsp/Workspace.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"
#include "support/ToolName.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
const std::string* Server::UnitText(const Analysis& analysis,
                                    const std::string& file) const {
  if (analysis.program) {
    for (const auto& unit : analysis.program->m_Units) {
      if (unit->m_Source->m_Path == file) {
        return &unit->m_Source->m_Text;
      }
    }
  }
  if (analysis.source && analysis.source->m_Path == file) {
    return &analysis.source->m_Text;
  }
  return nullptr;
}
Json Server::LocationJson(const Analysis& analysis, const Location& where,
                          LocationLines* indices) const {
  Json range;
  if (const auto* text = UnitText(analysis, where.m_File)) {
    range = indices ? indices->try_emplace(where.m_File, *text)
                          .first->second.Range(where.m_Bytes, utf8_)
                    : LineIndex(*text).Range(where.m_Bytes, utf8_);
  } else {
    auto point = [](std::pair<size_t, size_t> at) {
      return Json::Object()
          .Set("line",
               Json::Number(static_cast<int64_t>(at.first ? at.first - 1 : 0)))
          .Set("character", Json::Number(static_cast<int64_t>(
                                at.second ? at.second - 1 : 0)));
    };
    range = Json::Object()
                .Set("start", point(where.m_Start))
                .Set("end", point(where.m_End));
  }
  auto key = PathKey(where.m_File);
  auto uri = PathUri(fs::path(where.m_File));
  if (auto found = documents_.find(key); found != documents_.end()) {
    uri = found->second.uri;
  }
  return Json::Object()
      .Set("uri", Json::String(uri))
      .Set("range", std::move(range));
}
// An error inside another module is shown on the import that reaches it.
Span Server::ForeignAnchor(const Analysis& analysis,
                           const std::string& file) const {
  auto stem = FromU8(fs::path(file).replace_extension().generic_u8string());
  for (const auto& [path, span] : analysis.imports) {
    auto candidate = path;
    std::replace(candidate.begin(), candidate.end(), '.', '/');
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (stem.ends_with('/' + candidate)) {
        return span;
      }
      const auto slash = candidate.find_last_of('/');
      if (slash == std::string::npos) {
        break;
      }
      candidate.erase(slash);
    }
  }
  return analysis.imports.empty() ? Span{} : analysis.imports.front().second;
}
// The manual directory as a URI ending in '/': the docs/manual of the
// repository that holds `file` (nearest ancestor with
// docs/manual/13-diagnostics.md), empty outside one (D264: no link, no guess).
std::string ManualDirectoryUri(const std::string& file) {
  std::error_code error;
  auto directory = fs::path(file).parent_path();
  for (int depth = 0; depth < 32 && !directory.empty(); ++depth) {
    if (fs::is_regular_file(directory / "docs" / "manual" / "13-diagnostics.md",
                            error)) {
      return PathUri(directory / "docs" / "manual") + '/';
    }
    const auto parent = directory.parent_path();
    if (parent == directory) {
      break;
    }
    directory = parent;
  }
  return {};
}
// manual_directory_uri per directory, looked up once (up to 32 stats; hover
// asks on every move).
std::string Server::ManualUri(const std::string& file) const {
  // D363: a client without watched files never reports docs/manual coming or
  // going, so nothing would ever drop the cache. D366: there an entry lives 2
  // s, so hover moves reuse it while a manual created later still links on a
  // later publish.
  using Clock = std::chrono::steady_clock;
  constexpr auto kLifetime = std::chrono::seconds(2);
  const auto directory = fs::path(file).parent_path().string();
  const auto now = Clock::now();
  const std::lock_guard guard(manual_lock_);
  const auto found = manual_uris_.find(directory);
  if (found != manual_uris_.end() &&
      (watch_files_ || now - found->second.second < kLifetime)) {
    return found->second.first;
  }
  ++manual_lookups_;
  auto& entry = manual_uris_[directory];
  entry = {ManualDirectoryUri(file), now};
  return entry.first;
}
void Server::ForgetManualUris() {
  const std::lock_guard guard(manual_lock_);
  manual_uris_.clear();
}
Json Server::Diagnostics(const Analysis& analysis) const {
  const auto& source = *analysis.source;
  // Many origins can share a source file. Index it once per publication.
  LocationLines indices;
  const auto& lines =
      indices.try_emplace(source.m_Path, source.m_Text).first->second;
  auto diagnostics = Json::Array();
  std::optional<std::string>
      manual;  // looked up once, on the first indexed code
  for (const auto& diagnostic : source.m_Diagnostics) {
    const auto where =
        diagnostic.m_Location.value_or(source.Locate(diagnostic.m_Span));
    auto item = Json::Object();
    // A conservative rejection needs its qualification even when the client
    // cannot display origins. Keep legacy wording on unrelated diagnostics.
    const bool show_details =
        diagnostic.m_Facts &&
        (origin_locations_ || diagnostic.m_Facts->m_Kind != "proven" ||
         diagnostic.m_Code == DiagnosticRules::live_shared.code ||
         diagnostic.m_Facts->m_Rule == DiagnosticRules::ambiguous_closure.name);
    const auto summary = show_details
                             ? DiagnosticRules::human_summary(diagnostic)
                             : UserText(diagnostic.m_Message);
    auto message = summary;
    if (show_details) {
      DiagnosticRules::for_each_help(diagnostic, [&](const std::string& note) {
        message += '\n';
        message += note;
      });
    }
    auto related = Json::Array();
    if (where.m_File == source.m_Path ||
        PathKey(where.m_File) == PathKey(source.m_Path)) {
      item.Set("range", lines.Range(diagnostic.m_Span, utf8_));
    } else {
      item.Set("range",
               lines.Range(ForeignAnchor(analysis, where.m_File), utf8_));
      if (const auto* reason = Refusal(where.m_File)) {
        message = "imported module " + where.m_File +
                  " is open with editor analysis disabled: " + *reason;
      } else {
        std::string prefix = "in ";
        prefix += where.m_File;
        prefix += ':';
        prefix += std::to_string(where.m_Start.first);
        prefix += ':';
        prefix += std::to_string(where.m_Start.second);
        prefix += ": ";
        message.insert(0, prefix);
      }
      related.Push(Json::Object()
                       .Set("location", LocationJson(analysis, where, &indices))
                       .Set("message", Json::String(summary)));
    }
    for_each_related(
        diagnostic, origin_locations_,
        [&](const Location& at, const std::string& note) {
          related.Push(
              Json::Object()
                  .Set("location", LocationJson(analysis, at, &indices))
                  .Set("message", Json::String(UserText(note))));
        });
    item.Set("severity", Json::Number(1))
        .Set("code", Json::String(diagnostic.m_Code))
        .Set("source", Json::String(std::string(k_ToolName)))
        .Set("message", Json::String(message));
    if (!related.Items().empty()) {
      item.Set("relatedInformation", std::move(related));
    }
    // D344: only for a client that reads codeDescription.
    if (const auto explanation = code_descriptions_
                                     ? explain_diagnostic(diagnostic.m_Code)
                                     : std::nullopt) {
      if (!manual) {
        manual = ManualUri(source.m_Path);
      }
      if (!manual->empty()) {  // D264: the chapter section that shows the code,
                               // else the index
        item.Set(
            "codeDescription",
            Json::Object().Set(
                "href", Json::String(*manual + manual_link(*explanation))));
      }
    }
    diagnostics.Push(std::move(item));
  }
  for (const auto& warning :
       source.m_Warnings) {  // D347: own-file doc checks, warning severity
    auto item =
        Json::Object()
            .Set("range", lines.Range(warning.m_Span, utf8_))
            .Set("severity",
                 Json::Number(warning.m_LintLevel == LintLevel::Info    ? 3
                              : warning.m_LintLevel >= LintLevel::Error ? 1
                                                                       : 2))
            .Set("code", Json::String(warning.m_Code))
            .Set("source", Json::String(std::string(k_ToolName)))
            .Set("message", Json::String(UserText(warning.m_Message)));
    if (warning.m_Code == DiagnosticRules::deprecated_use.code) {
      item.Set("tags", Json::Array().Push(Json::Number(2)));
    }
    // D348: doc warnings link their manual section like errors do (W07xx /
    // E07xx indexed).
    if (const auto explanation = code_descriptions_
                                     ? explain_diagnostic(warning.m_Code)
                                     : std::nullopt) {
      if (!manual) {
        manual = ManualUri(source.m_Path);
      }
      if (!manual->empty()) {
        item.Set(
            "codeDescription",
            Json::Object().Set(
                "href", Json::String(*manual + manual_link(*explanation))));
      }
    }
    diagnostics.Push(std::move(item));
  }
  if (!analysis.context_note.empty()) {
    diagnostics.Push(Json::Object()
                         .Set("range", lines.Range({0, 0}, utf8_))
                         .Set("severity", Json::Number(2))
                         .Set("code", Json::String("project-context"))
                         .Set("source", Json::String(std::string(k_ToolName)))
                         .Set("message", Json::String(analysis.context_note)));
  }
  // D361: a standalone file under a workspace folder whose module name
  // disagrees with its path is left out of the workspace index (references,
  // rename, workspace symbols): say so. D365: so is a file under a manifest
  // directory outside its packages' source roots.
  if (!analysis.spellings && !folders_.empty() &&
      (analysis.context_note.empty() || analysis.outside_roots)) {
    const auto path = NormalizeProjectPath(fs::path(source.m_Path));
    if (UnderFolders(path, folders_) && analysis.outside_roots) {
      diagnostics.Push(
          Json::Object()
              .Set("range", lines.Range({0, 0}, utf8_))
              .Set("severity", Json::Number(2))
              .Set("code", Json::String("workspace-index"))
              .Set("source", Json::String(std::string(k_ToolName)))
              .Set("message",
                   Json::String(
                       "file is under a package manifest's directory but "
                       "outside "
                       "its package source roots, so the workspace index "
                       "(references, rename, workspace symbols) leaves this "
                       "file "
                       "out")));
    } else if (UnderFolders(path, folders_)) {
      if (const auto bad = ResolveModulePath(source.m_Text, path).mismatch) {
        diagnostics.Push(
            Json::Object()
                .Set("range", lines.Range(*bad, utf8_))
                .Set("severity", Json::Number(2))
                .Set("code", Json::String("workspace-index"))
                .Set("source", Json::String(std::string(k_ToolName)))
                .Set("message",
                     Json::String(
                         "module name does not match the file's path, so the "
                         "workspace index (references, rename, workspace "
                         "symbols) leaves this file out")));
      }
    }
  }
  for (const auto& span : analysis.inactive) {
    diagnostics.Push(Json::Object()
                         .Set("range", lines.Range(span, utf8_))
                         .Set("severity", Json::Number(4))
                         .Set("code", Json::String("inactive-target"))
                         .Set("source", Json::String(std::string(k_ToolName)))
                         .Set("message", Json::String("inactive for target '" +
                                                      analysis.target + "'"))
                         .Set("tags", Json::Array().Push(Json::Number(1))));
  }
  return diagnostics;
}
// Hover on a compiler diagnostic's range: the explain text of its code (D264).
// Own-file errors only; the first in diagnostic order wins. D344: the explained
// spans are indexed once per analysis, so a hover never scans every diagnostic.
std::optional<std::pair<Span, std::string>> Server::DiagnosticHover(
    Analysis& analysis, size_t offset) const {
  const auto& source = *analysis.source;
  if (!analysis.explained_spans) {
    std::vector<IntervalIndex::Entry> entries;
    for (size_t i = 0; i < source.m_Diagnostics.size(); ++i) {
      const auto& diagnostic = source.m_Diagnostics[i];
      const auto& file =
          diagnostic.m_Location ? diagnostic.m_Location->m_File : source.m_Path;
      if ((file == source.m_Path || PathKey(file) == PathKey(source.m_Path)) &&
          explain_diagnostic(diagnostic.m_Code)) {
        entries.push_back({diagnostic.m_Span.m_Start, diagnostic.m_Span.m_End, i});
      }
    }
    // D348: the open file's doc warnings explain too (ids after the errors').
    for (size_t i = 0; i < source.m_Warnings.size(); ++i) {
      const auto& warning = source.m_Warnings[i];
      if (explain_diagnostic(warning.m_Code)) {
        entries.push_back({warning.m_Span.m_Start, warning.m_Span.m_End,
                           source.m_Diagnostics.size() + i});
      }
    }
    analysis.explained_spans.emplace(std::move(entries));
  }
  const auto ids = analysis.explained_spans->Containing(offset);
  if (ids.empty()) {
    return std::nullopt;
  }
  // D353: an error wins over a doc warning by severity, not by id order.
  const auto id = LowestRank(
      ids, [&](size_t hit) { return hit < source.m_Diagnostics.size() ? 1 : 2; });
  const auto& diagnostic =
      id < source.m_Diagnostics.size()
          ? source.m_Diagnostics[id]
          : source.m_Warnings[id - source.m_Diagnostics.size()];
  return std::pair{diagnostic.m_Span,
                   explain_markdown(*explain_diagnostic(diagnostic.m_Code),
                                    ManualUri(source.m_Path))};
}
void Server::Publish(Document& document) {
  if (!document.analysis || document.analysis->version != document.version ||
      document.analysis->generation != document.generation ||
      (document.published && *document.published > document.version)) {
    return;
  }
  document.published = document.version;
  const PackageSpellingScope spelling(document.analysis->spellings);  // D237
  Send(Notification("textDocument/publishDiagnostics",
                    Json::Object()
                        .Set("uri", Json::String(document.uri))
                        .Set("version", Json::Number(document.version))
                        .Set("diagnostics", Diagnostics(*document.analysis))));
}
void Server::PublishRefused(Document& document) {
  document.published = document.version;
  Send(Notification(
      "textDocument/publishDiagnostics",
      Json::Object()
          .Set("uri", Json::String(document.uri))
          .Set("version", Json::Number(document.version))
          .Set("diagnostics",
               Json::Array().Push(
                   Json::Object()
                       .Set("range",
                            LineIndex(document.text).Range({0, 0}, utf8_))
                       .Set("severity", Json::Number(1))
                       .Set("code", Json::String("E0002"))
                       .Set("source", Json::String(std::string(k_ToolName)))
                       .Set("message", Json::String(document.refused))))));
}
}  // namespace Agni::lsp
