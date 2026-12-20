// Diagnostics: compiler diagnostics as LSP publishDiagnostics.
#include "lsp/internal/project_context.h"
#include "../diagnostic_index.hpp"
#include "../diagnostic_related.hpp"
#include "../diagnostic_rules.hpp"
#include "lsp/server.h"
#include "support/tool_name.h"

namespace crux::lsp {
const std::string* Server::unit_text(const Analysis& analysis, const std::string& file) const {
    if (analysis.program) {
        for (const auto& unit : analysis.program->units) {
            if (unit->source->path == file) {
                return &unit->source->text;
            }
        }
    }
    if (analysis.source && analysis.source->path == file) {
        return &analysis.source->text;
    }
    return nullptr;
}
Json Server::location(const Analysis& analysis, const Location& where,
                      LocationLines* indices) const {
    Json range;
    if (const auto* text = unit_text(analysis, where.file)) {
        range = indices
                    ? indices->try_emplace(where.file, *text).first->second.range(where.bytes, utf8)
                    : LineIndex(*text).range(where.bytes, utf8);
    } else {
        auto point = [](std::pair<size_t, size_t> at) {
            return Json::Object()
                .Set("line", Json::Number(static_cast<int64_t>(at.first ? at.first - 1 : 0)))
                .Set("character",
                     Json::Number(static_cast<int64_t>(at.second ? at.second - 1 : 0)));
        };
        range = Json::Object().Set("start", point(where.start)).Set("end", point(where.end));
    }
    auto key = path_key(where.file);
    auto uri = path_uri(fs::path(where.file));
    if (auto found = documents.find(key); found != documents.end()) {
        uri = found->second.uri;
    }
    return Json::Object().Set("uri", Json::String(uri)).Set("range", std::move(range));
}
// An error inside another module is shown on the import that reaches it.
Span Server::foreign_anchor(const Analysis& analysis, const std::string& file) const {
    auto stem = from_u8(fs::path(file).replace_extension().generic_u8string());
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
// The manual directory as a URI ending in '/': the docs/manual of the repository that holds `file`
// (nearest ancestor with docs/manual/13-diagnostics.md), empty outside one (D264: no link, no
// guess).
std::string manual_directory_uri(const std::string& file) {
    std::error_code error;
    auto directory = fs::path(file).parent_path();
    for (int depth = 0; depth < 32 && !directory.empty(); ++depth) {
        if (fs::is_regular_file(directory / "docs" / "manual" / "13-diagnostics.md", error)) {
            return path_uri(directory / "docs" / "manual") + '/';
        }
        const auto parent = directory.parent_path();
        if (parent == directory) {
            break;
        }
        directory = parent;
    }
    return {};
}
// manual_directory_uri per directory, looked up once (up to 32 stats; hover asks on every move).
std::string Server::manual_uri(const std::string& file) const {
    // D363: a client without watched files never reports docs/manual coming or going, so
    // nothing would ever drop the cache. D366: there an entry lives 2 s, so hover moves reuse
    // it while a manual created later still links on a later publish.
    using Clock = std::chrono::steady_clock;
    constexpr auto lifetime = std::chrono::seconds(2);
    const auto directory = fs::path(file).parent_path().string();
    const auto now = Clock::now();
    const std::lock_guard guard(manual_lock);
    const auto found = manual_uris.find(directory);
    if (found != manual_uris.end() && (watch_files || now - found->second.second < lifetime)) {
        return found->second.first;
    }
    ++manual_lookups;
    auto& entry = manual_uris[directory];
    entry = {manual_directory_uri(file), now};
    return entry.first;
}
void Server::forget_manual_uris() {
    const std::lock_guard guard(manual_lock);
    manual_uris.clear();
}
Json Server::diagnostics(const Analysis& analysis) const {
    const auto& source = *analysis.source;
    // Many origins can share a source file. Index it once per publication.
    LocationLines indices;
    const auto& lines = indices.try_emplace(source.path, source.text).first->second;
    auto diagnostics = Json::Array();
    std::optional<std::string> manual; // looked up once, on the first indexed code
    for (const auto& diagnostic : source.diagnostics) {
        const auto where = diagnostic.location.value_or(source.locate(diagnostic.span));
        auto item = Json::Object();
        // A conservative rejection needs its qualification even when the client
        // cannot display origins. Keep legacy wording on unrelated diagnostics.
        const bool show_details =
            diagnostic.facts &&
            (origin_locations || diagnostic.facts->kind != "proven" ||
             diagnostic.code == diagnostic_rules::live_shared.code ||
             diagnostic.facts->rule == diagnostic_rules::ambiguous_closure.name);
        const auto summary = show_details ? diagnostic_rules::human_summary(diagnostic)
                                          : user_text(diagnostic.message);
        auto message = summary;
        if (show_details) {
            diagnostic_rules::for_each_help(diagnostic, [&](const std::string& note) {
                message += '\n';
                message += note;
            });
        }
        auto related = Json::Array();
        if (where.file == source.path || path_key(where.file) == path_key(source.path)) {
            item.Set("range", lines.range(diagnostic.span, utf8));
        } else {
            item.Set("range", lines.range(foreign_anchor(analysis, where.file), utf8));
            if (const auto* reason = refusal(where.file)) {
                message = "imported module " + where.file +
                          " is open with editor analysis disabled: " + *reason;
            } else {
                std::string prefix = "in ";
                prefix += where.file;
                prefix += ':';
                prefix += std::to_string(where.start.first);
                prefix += ':';
                prefix += std::to_string(where.start.second);
                prefix += ": ";
                message.insert(0, prefix);
            }
            related.Push(Json::Object()
                             .Set("location", location(analysis, where, &indices))
                             .Set("message", Json::String(summary)));
        }
        for_each_related(diagnostic, origin_locations,
                         [&](const Location& at, const std::string& note) {
                             related.Push(Json::Object()
                                              .Set("location", location(analysis, at, &indices))
                                              .Set("message", Json::String(user_text(note))));
                         });
        item.Set("severity", Json::Number(1))
            .Set("code", Json::String(diagnostic.code))
            .Set("source", Json::String(std::string(tool_name)))
            .Set("message", Json::String(message));
        if (!related.Items().empty()) {
            item.Set("relatedInformation", std::move(related));
        }
        // D344: only for a client that reads codeDescription.
        if (const auto explanation =
                code_descriptions ? explain_diagnostic(diagnostic.code) : std::nullopt) {
            if (!manual) {
                manual = manual_uri(source.path);
            }
            if (!manual->empty()) { // D264: the chapter section that shows the code, else the index
                item.Set(
                    "codeDescription",
                    Json::Object().Set("href", Json::String(*manual + manual_link(*explanation))));
            }
        }
        diagnostics.Push(std::move(item));
    }
    for (const auto& warning : source.warnings) { // D347: own-file doc checks, warning severity
        auto item = Json::Object()
                        .Set("range", lines.range(warning.span, utf8))
                        .Set("severity", Json::Number(warning.lint_level == LintLevel::Info    ? 3
                                                      : warning.lint_level >= LintLevel::Error ? 1
                                                                                               : 2))
                        .Set("code", Json::String(warning.code))
                        .Set("source", Json::String(std::string(tool_name)))
                        .Set("message", Json::String(user_text(warning.message)));
        if (warning.code == diagnostic_rules::deprecated_use.code) {
            item.Set("tags", Json::Array().Push(Json::Number(2)));
        }
        // D348: doc warnings link their manual section like errors do (W07xx / E07xx indexed).
        if (const auto explanation =
                code_descriptions ? explain_diagnostic(warning.code) : std::nullopt) {
            if (!manual) {
                manual = manual_uri(source.path);
            }
            if (!manual->empty()) {
                item.Set(
                    "codeDescription",
                    Json::Object().Set("href", Json::String(*manual + manual_link(*explanation))));
            }
        }
        diagnostics.Push(std::move(item));
    }
    if (!analysis.context_note.empty()) {
        diagnostics.Push(Json::Object()
                             .Set("range", lines.range({0, 0}, utf8))
                             .Set("severity", Json::Number(2))
                             .Set("code", Json::String("project-context"))
                             .Set("source", Json::String(std::string(tool_name)))
                             .Set("message", Json::String(analysis.context_note)));
    }
    // D361: a standalone file under a workspace folder whose module name disagrees with its
    // path is left out of the workspace index (references, rename, workspace symbols): say so.
    // D365: so is a file under a manifest directory outside its packages' source roots.
    if (!analysis.spellings && !folders.empty() &&
        (analysis.context_note.empty() || analysis.outside_roots)) {
        const auto path = NormalizeProjectPath(fs::path(source.path));
        if (under_folders(path, folders) && analysis.outside_roots) {
            diagnostics.Push(
                Json::Object()
                    .Set("range", lines.range({0, 0}, utf8))
                    .Set("severity", Json::Number(2))
                    .Set("code", Json::String("workspace-index"))
                    .Set("source", Json::String(std::string(tool_name)))
                    .Set("message",
                         Json::String("file is under a package manifest's directory but outside "
                                      "its package source roots, so the workspace index "
                                      "(references, rename, workspace symbols) leaves this file "
                                      "out")));
        } else if (under_folders(path, folders)) {
            if (const auto bad = module_path(source.text, path).mismatch) {
                diagnostics.Push(
                    Json::Object()
                        .Set("range", lines.range(*bad, utf8))
                        .Set("severity", Json::Number(2))
                        .Set("code", Json::String("workspace-index"))
                        .Set("source", Json::String(std::string(tool_name)))
                        .Set("message",
                             Json::String("module name does not match the file's path, so the "
                                          "workspace index (references, rename, workspace "
                                          "symbols) leaves this file out")));
            }
        }
    }
    for (const auto& span : analysis.inactive) {
        diagnostics.Push(
            Json::Object()
                .Set("range", lines.range(span, utf8))
                .Set("severity", Json::Number(4))
                .Set("code", Json::String("inactive-target"))
                .Set("source", Json::String(std::string(tool_name)))
                .Set("message", Json::String("inactive for target '" + analysis.target + "'"))
                .Set("tags", Json::Array().Push(Json::Number(1))));
    }
    return diagnostics;
}
// Hover on a compiler diagnostic's range: the explain text of its code (D264). Own-file errors
// only; the first in diagnostic order wins. D344: the explained spans are indexed once per
// analysis, so a hover never scans every diagnostic.
std::optional<std::pair<Span, std::string>> Server::diagnostic_hover(Analysis& analysis,
                                                                     size_t offset) const {
    const auto& source = *analysis.source;
    if (!analysis.explained_spans) {
        std::vector<IntervalIndex::Entry> entries;
        for (size_t i = 0; i < source.diagnostics.size(); ++i) {
            const auto& diagnostic = source.diagnostics[i];
            const auto& file = diagnostic.location ? diagnostic.location->file : source.path;
            if ((file == source.path || path_key(file) == path_key(source.path)) &&
                explain_diagnostic(diagnostic.code)) {
                entries.push_back({diagnostic.span.start, diagnostic.span.end, i});
            }
        }
        // D348: the open file's doc warnings explain too (ids after the errors').
        for (size_t i = 0; i < source.warnings.size(); ++i) {
            const auto& warning = source.warnings[i];
            if (explain_diagnostic(warning.code)) {
                entries.push_back(
                    {warning.span.start, warning.span.end, source.diagnostics.size() + i});
            }
        }
        analysis.explained_spans.emplace(std::move(entries));
    }
    const auto ids = analysis.explained_spans->containing(offset);
    if (ids.empty()) {
        return std::nullopt;
    }
    // D353: an error wins over a doc warning by severity, not by id order.
    const auto id =
        lowest_rank(ids, [&](size_t hit) { return hit < source.diagnostics.size() ? 1 : 2; });
    const auto& diagnostic = id < source.diagnostics.size()
                                 ? source.diagnostics[id]
                                 : source.warnings[id - source.diagnostics.size()];
    return std::pair{diagnostic.span, explain_markdown(*explain_diagnostic(diagnostic.code),
                                                       manual_uri(source.path))};
}
void Server::publish(Document& document) {
    if (!document.analysis || document.analysis->version != document.version ||
        document.analysis->generation != document.generation ||
        (document.published && *document.published > document.version)) {
        return;
    }
    document.published = document.version;
    const PackageSpellingScope spelling(document.analysis->spellings); // D237
    send(notification("textDocument/publishDiagnostics",
                      Json::Object()
                          .Set("uri", Json::String(document.uri))
                          .Set("version", Json::Number(document.version))
                          .Set("diagnostics", diagnostics(*document.analysis))));
}
void Server::publish_refused(Document& document) {
    document.published = document.version;
    send(notification(
        "textDocument/publishDiagnostics",
        Json::Object()
            .Set("uri", Json::String(document.uri))
            .Set("version", Json::Number(document.version))
            .Set("diagnostics",
                 Json::Array().Push(Json::Object()
                                        .Set("range", LineIndex(document.text).range({0, 0}, utf8))
                                        .Set("severity", Json::Number(1))
                                        .Set("code", Json::String("E0002"))
                                        .Set("source", Json::String(std::string(tool_name)))
                                        .Set("message", Json::String(document.refused))))));
}
} // namespace crux::lsp
