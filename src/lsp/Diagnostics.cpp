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

namespace Agni::Lsp
{
using Agni::Protocol::Json;
auto Server::UnitText(const Analysis& analysis, const std::string& file) const -> const std::string*
{
    if (analysis.m_Program)
    {
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (unit->m_Source->m_Path == file)
            {
                return &unit->m_Source->m_Text;
            }
        }
    }
    if (analysis.m_Source && analysis.m_Source->m_Path == file)
    {
        return &analysis.m_Source->m_Text;
    }
    return nullptr;
}
auto Server::LocationJson(const Analysis& analysis, const Location& where, LocationLines* indices) const -> Json
{
    Json range;
    if (const auto* text = UnitText(analysis, where.m_File))
    {
        range = indices ? indices->try_emplace(where.m_File, *text).first->second.Range(where.m_Bytes, m_Utf8)
                        : LineIndex(*text).Range(where.m_Bytes, m_Utf8);
    }
    else
    {
        const auto k_Point = [](std::pair<size_t, size_t> at)
        {
            return Json::Object()
                .Set("line", Json::Number(static_cast<int64_t>(at.first ? at.first - 1 : 0)))
                .Set("character", Json::Number(static_cast<int64_t>(at.second ? at.second - 1 : 0)));
        };
        range = Json::Object().Set("start", k_Point(where.m_Start)).Set("end", k_Point(where.m_End));
    }
    const auto k_Key = PathKey(where.m_File);
    auto uri = PathUri(Fs::path(where.m_File));
    if (const auto k_Found = m_Documents.find(k_Key); k_Found != m_Documents.end())
    {
        uri = k_Found->second.m_Uri;
    }
    return Json::Object().Set("uri", Json::String(uri)).Set("range", std::move(range));
}
// An error inside another module is shown on the import that reaches it.
auto Server::ForeignAnchor(const Analysis& analysis, const std::string& file) const -> Span
{
    const auto k_Stem = FromU8(Fs::path(file).replace_extension().generic_u8string());
    for (const auto& [k_Path, k_Span] : analysis.m_Imports)
    {
        auto candidate = k_Path;
        std::replace(candidate.begin(), candidate.end(), '.', '/');
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            if (k_Stem.ends_with('/' + candidate))
            {
                return k_Span;
            }
            const auto k_Slash = candidate.find_last_of('/');
            if (k_Slash == std::string::npos)
            {
                break;
            }
            candidate.erase(k_Slash);
        }
    }
    return analysis.m_Imports.empty() ? Span{} : analysis.m_Imports.front().second;
}
// The manual directory as a URI ending in '/': the docs/manual of the
// repository that holds `file` (nearest ancestor with
// docs/manual/13-diagnostics.md), empty outside one (D264: no link, no guess).
auto ManualDirectoryUri(const std::string& file) -> std::string
{
    std::error_code error;
    auto directory = Fs::path(file).parent_path();
    for (int depth = 0; depth < 32 && !directory.empty(); ++depth)
    {
        if (Fs::is_regular_file(directory / "docs" / "manual" / "13-diagnostics.md", error))
        {
            return PathUri(directory / "docs" / "manual") + '/';
        }
        const auto k_Parent = directory.parent_path();
        if (k_Parent == directory)
        {
            break;
        }
        directory = k_Parent;
    }
    return {};
}
// manual_directory_uri per directory, looked up once (up to 32 stats; hover
// asks on every move).
auto Server::ManualUri(const std::string& file) const -> std::string
{
    // D363: a client without watched files never reports docs/manual coming or
    // going, so nothing would ever drop the cache. D366: there an entry lives 2
    // s, so hover moves reuse it while a manual created later still links on a
    // later publish.
    using Clock = std::chrono::steady_clock;
    constexpr auto k_Lifetime = std::chrono::seconds(2);
    const auto k_Directory = Fs::path(file).parent_path().string();
    const auto k_Now = Clock::now();
    const std::lock_guard k_Guard(m_ManualLock);
    const auto k_Found = m_ManualUris.find(k_Directory);
    if (k_Found != m_ManualUris.end() && (m_WatchFiles || k_Now - k_Found->second.second < k_Lifetime))
    {
        return k_Found->second.first;
    }
    ++m_ManualLookups;
    auto& entry = m_ManualUris[k_Directory];
    entry = {ManualDirectoryUri(file), k_Now};
    return entry.first;
}
void Server::ForgetManualUris()
{
    const std::lock_guard k_Guard(m_ManualLock);
    m_ManualUris.clear();
}
auto Server::Diagnostics(const Analysis& analysis) const -> Json
{
    const auto& source = *analysis.m_Source;
    // Many origins can share a source file. Index it once per publication.
    LocationLines indices;
    const auto& lines = indices.try_emplace(source.m_Path, source.m_Text).first->second;
    auto diagnostics = Json::Array();
    std::optional<std::string> manual; // looked up once, on the first indexed code
    for (const auto& diagnostic : source.m_Diagnostics)
    {
        const auto k_Where = diagnostic.m_Location.value_or(source.Locate(diagnostic.m_Span));
        auto item = Json::Object();
        // A conservative rejection needs its qualification even when the client
        // cannot display origins. Keep legacy wording on unrelated diagnostics.
        const bool k_ShowDetails =
            diagnostic.m_Facts && (m_OriginLocations || diagnostic.m_Facts->m_Kind != "proven" ||
                                   diagnostic.m_Code == DiagnosticRules::live_shared.code ||
                                   diagnostic.m_Facts->m_Rule == DiagnosticRules::ambiguous_closure.name);
        const auto k_Summary =
            k_ShowDetails ? DiagnosticRules::human_summary(diagnostic) : UserText(diagnostic.m_Message);
        auto message = k_Summary;
        if (k_ShowDetails)
        {
            DiagnosticRules::for_each_help(diagnostic,
                                           [&](const std::string& note)
                                           {
                                               message += '\n';
                                               message += note;
                                           });
        }
        auto related = Json::Array();
        if (k_Where.m_File == source.m_Path || PathKey(k_Where.m_File) == PathKey(source.m_Path))
        {
            item.Set("range", lines.Range(diagnostic.m_Span, m_Utf8));
        }
        else
        {
            item.Set("range", lines.Range(ForeignAnchor(analysis, k_Where.m_File), m_Utf8));
            if (const auto* reason = Refusal(k_Where.m_File))
            {
                message = "imported module " + k_Where.m_File + " is open with editor analysis disabled: " + *reason;
            }
            else
            {
                std::string prefix = "in ";
                prefix += k_Where.m_File;
                prefix += ':';
                prefix += std::to_string(k_Where.m_Start.first);
                prefix += ':';
                prefix += std::to_string(k_Where.m_Start.second);
                prefix += ": ";
                message.insert(0, prefix);
            }
            related.Push(Json::Object()
                             .Set("location", LocationJson(analysis, k_Where, &indices))
                             .Set("message", Json::String(k_Summary)));
        }
        for_each_related(diagnostic, m_OriginLocations,
                         [&](const Location& at, const std::string& note)
                         {
                             related.Push(Json::Object()
                                              .Set("location", LocationJson(analysis, at, &indices))
                                              .Set("message", Json::String(UserText(note))));
                         });
        item.Set("severity", Json::Number(1))
            .Set("code", Json::String(diagnostic.m_Code))
            .Set("source", Json::String(std::string(k_ToolName)))
            .Set("message", Json::String(message));
        if (!related.Items().empty())
        {
            item.Set("relatedInformation", std::move(related));
        }
        // D344: only for a client that reads codeDescription.
        if (const auto k_Explanation = m_CodeDescriptions ? explain_diagnostic(diagnostic.m_Code) : std::nullopt)
        {
            if (!manual)
            {
                manual = ManualUri(source.m_Path);
            }
            if (!manual->empty())
            { // D264: the chapter section that shows the code,
              // else the index
                item.Set("codeDescription",
                         Json::Object().Set("href", Json::String(*manual + manual_link(*k_Explanation))));
            }
        }
        diagnostics.Push(std::move(item));
    }
    for (const auto& warning : source.m_Warnings)
    { // D347: own-file doc checks, warning severity
        auto item = Json::Object()
                        .Set("range", lines.Range(warning.m_Span, m_Utf8))
                        .Set("severity", Json::Number(warning.m_LintLevel == LintLevel::Info    ? 3
                                                      : warning.m_LintLevel >= LintLevel::Error ? 1
                                                                                                : 2))
                        .Set("code", Json::String(warning.m_Code))
                        .Set("source", Json::String(std::string(k_ToolName)))
                        .Set("message", Json::String(UserText(warning.m_Message)));
        if (warning.m_Code == DiagnosticRules::deprecated_use.code)
        {
            item.Set("tags", Json::Array().Push(Json::Number(2)));
        }
        // D348: doc warnings link their manual section like errors do (W07xx /
        // E07xx indexed).
        if (const auto k_Explanation = m_CodeDescriptions ? explain_diagnostic(warning.m_Code) : std::nullopt)
        {
            if (!manual)
            {
                manual = ManualUri(source.m_Path);
            }
            if (!manual->empty())
            {
                item.Set("codeDescription",
                         Json::Object().Set("href", Json::String(*manual + manual_link(*k_Explanation))));
            }
        }
        diagnostics.Push(std::move(item));
    }
    if (!analysis.m_ContextNote.empty())
    {
        diagnostics.Push(Json::Object()
                             .Set("range", lines.Range({0, 0}, m_Utf8))
                             .Set("severity", Json::Number(2))
                             .Set("code", Json::String("project-context"))
                             .Set("source", Json::String(std::string(k_ToolName)))
                             .Set("message", Json::String(analysis.m_ContextNote)));
    }
    // D361: a standalone file under a workspace folder whose module name
    // disagrees with its path is left out of the workspace index (references,
    // rename, workspace symbols): say so. D365: so is a file under a manifest
    // directory outside its packages' source roots.
    if (!analysis.m_Spellings && !m_Folders.empty() && (analysis.m_ContextNote.empty() || analysis.m_OutsideRoots))
    {
        const auto k_Path = NormalizeProjectPath(Fs::path(source.m_Path));
        if (UnderFolders(k_Path, m_Folders) && analysis.m_OutsideRoots)
        {
            diagnostics.Push(Json::Object()
                                 .Set("range", lines.Range({0, 0}, m_Utf8))
                                 .Set("severity", Json::Number(2))
                                 .Set("code", Json::String("workspace-index"))
                                 .Set("source", Json::String(std::string(k_ToolName)))
                                 .Set("message", Json::String("file is under a package manifest's directory but "
                                                              "outside "
                                                              "its package source roots, so the workspace index "
                                                              "(references, rename, workspace symbols) leaves this "
                                                              "file "
                                                              "out")));
        }
        else if (UnderFolders(k_Path, m_Folders))
        {
            if (const auto k_Bad = ResolveModulePath(source.m_Text, k_Path).m_Mismatch)
            {
                diagnostics.Push(Json::Object()
                                     .Set("range", lines.Range(*k_Bad, m_Utf8))
                                     .Set("severity", Json::Number(2))
                                     .Set("code", Json::String("workspace-index"))
                                     .Set("source", Json::String(std::string(k_ToolName)))
                                     .Set("message", Json::String("module name does not match the file's path, so the "
                                                                  "workspace index (references, rename, workspace "
                                                                  "symbols) leaves this file out")));
            }
        }
    }
    for (const auto& span : analysis.m_Inactive)
    {
        diagnostics.Push(Json::Object()
                             .Set("range", lines.Range(span, m_Utf8))
                             .Set("severity", Json::Number(4))
                             .Set("code", Json::String("inactive-target"))
                             .Set("source", Json::String(std::string(k_ToolName)))
                             .Set("message", Json::String("inactive for target '" + analysis.m_Target + "'"))
                             .Set("tags", Json::Array().Push(Json::Number(1))));
    }
    return diagnostics;
}
// Hover on a compiler diagnostic's range: the explain text of its code (D264).
// Own-file errors only; the first in diagnostic order wins. D344: the explained
// spans are indexed once per analysis, so a hover never scans every diagnostic.
auto Server::DiagnosticHover(Analysis& analysis, size_t offset) const -> std::optional<std::pair<Span, std::string>>
{
    const auto& source = *analysis.m_Source;
    if (!analysis.m_ExplainedSpans)
    {
        std::vector<IntervalIndex::Entry> entries;
        for (size_t i = 0; i < source.m_Diagnostics.size(); ++i)
        {
            const auto& diagnostic = source.m_Diagnostics[i];
            const auto& file = diagnostic.m_Location ? diagnostic.m_Location->m_File : source.m_Path;
            if ((file == source.m_Path || PathKey(file) == PathKey(source.m_Path)) &&
                explain_diagnostic(diagnostic.m_Code))
            {
                entries.push_back({diagnostic.m_Span.m_Start, diagnostic.m_Span.m_End, i});
            }
        }
        // D348: the open file's doc warnings explain too (ids after the errors').
        for (size_t i = 0; i < source.m_Warnings.size(); ++i)
        {
            const auto& warning = source.m_Warnings[i];
            if (explain_diagnostic(warning.m_Code))
            {
                entries.push_back({warning.m_Span.m_Start, warning.m_Span.m_End, source.m_Diagnostics.size() + i});
            }
        }
        analysis.m_ExplainedSpans.emplace(std::move(entries));
    }
    const auto k_Ids = analysis.m_ExplainedSpans->Containing(offset);
    if (k_Ids.empty())
    {
        return std::nullopt;
    }
    // D353: an error wins over a doc warning by severity, not by id order.
    const auto k_Id = LowestRank(k_Ids,
                                 [&](size_t hit)
                                 {
                                     return hit < source.m_Diagnostics.size() ? 1 : 2;
                                 });
    const auto& diagnostic = k_Id < source.m_Diagnostics.size() ? source.m_Diagnostics[k_Id]
                                                                : source.m_Warnings[k_Id - source.m_Diagnostics.size()];
    const auto k_Explained = explain_diagnostic(diagnostic.m_Code);
    if (!k_Explained)
    {
        return std::nullopt;
    }
    return std::pair{diagnostic.m_Span, explain_markdown(*k_Explained, ManualUri(source.m_Path))};
}
void Server::Publish(Document& document)
{
    if (!document.m_Analysis || document.m_Analysis->m_Version != document.m_Version ||
        document.m_Analysis->m_Generation != document.m_Generation ||
        (document.m_Published && *document.m_Published > document.m_Version))
    {
        return;
    }
    document.m_Published = document.m_Version;
    const PackageSpellingScope k_Spelling(document.m_Analysis->m_Spellings); // D237
    Send(Notification("textDocument/publishDiagnostics", Json::Object()
                                                             .Set("uri", Json::String(document.m_Uri))
                                                             .Set("version", Json::Number(document.m_Version))
                                                             .Set("diagnostics", Diagnostics(*document.m_Analysis))));
}
void Server::PublishRefused(Document& document) const
{
    document.m_Published = document.m_Version;
    Send(Notification(
        "textDocument/publishDiagnostics",
        Json::Object()
            .Set("uri", Json::String(document.m_Uri))
            .Set("version", Json::Number(document.m_Version))
            .Set("diagnostics", Json::Array().Push(Json::Object()
                                                       .Set("range", LineIndex(document.m_Text).Range({0, 0}, m_Utf8))
                                                       .Set("severity", Json::Number(1))
                                                       .Set("code", Json::String("E0002"))
                                                       .Set("source", Json::String(std::string(k_ToolName)))
                                                       .Set("message", Json::String(document.m_Refused))))));
}
} // namespace Agni::Lsp
