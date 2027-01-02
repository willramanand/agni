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
#include "NativeTools.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

void Server::DidOpen(const Json& params)
{
    const auto* document = params.Get("textDocument");
    const auto* uri = document ? document->StringAt("uri") : nullptr;
    const auto* text = document ? document->StringAt("text") : nullptr;
    const auto k_Version = document ? document->IntegerAt("version") : std::nullopt;
    if (!uri || !text || !k_Version)
    {
        Log("didOpen ignored: invalid parameters");
        return;
    }
    auto path = UriPath(*uri);
    if (!path)
    {
        ShowMessage(2, "Agni analysis supports file: URIs only: " + *uri);
        return;
    }
    const auto k_Key = PathKey(*path);
    if (!m_Documents.contains(k_Key) && m_Documents.size() >= k_MaxOpenDocuments)
    {
        ShowMessage(1, "Agni language server: open-document limit of " + std::to_string(k_MaxOpenDocuments) +
                           " reached; " + *uri + " is not analyzed");
        return;
    }
    auto& stored = m_Documents[k_Key];
    stored = Document{};
    stored.m_Uri = *uri;
    stored.m_Key = k_Key;
    stored.m_Path = NormalizeProjectPath(*path);
    stored.m_Version = *k_Version;
    Invalidate(stored, true);
    if (text->size() > k_MaxDocumentBytes)
    {
        Refuse(stored, "document exceeds the 4 MiB analysis limit; editor features are "
                       "disabled for it");
    }
    else if (OpenBytes() + text->size() > k_MaxOpenBytes)
    {
        Refuse(stored, "open documents exceed the 64 MiB total limit; editor features are "
                       "disabled for this document");
    }
    else
    {
        stored.m_Text = *text;
    }
    MarkDependentsStale(k_Key);
}

void Server::DidChange(const Json& params)
{
    auto* document = Find(&params);
    const auto* identifier = params.Get("textDocument");
    const auto k_Version = identifier ? identifier->IntegerAt("version") : std::nullopt;
    const auto* changes = params.Get("contentChanges");
    if (!document || !k_Version || !changes || !changes->IsArray())
    {
        Log("didChange ignored: unknown document or invalid parameters");
        return;
    }
    if (*k_Version <= document->m_Version)
    {
        Log("didChange ignored: version " + std::to_string(*k_Version) + " is not newer than " +
            std::to_string(document->m_Version));
        return;
    }
    document->m_Version = *k_Version;
    Invalidate(*document, true);
    document->TextChanged();
    if (changes->Items().size() > k_MaxContentChanges)
    {
        Refuse(*document, "a change carried more than 1024 edits; reopen the document");
        return;
    }
    for (const auto& change : changes->Items())
    {
        const auto* text = change.StringAt("text");
        if (!text)
        {
            Refuse(*document, "invalid content change; reopen the document");
            return;
        }
        const auto* range = change.Get("range");
        if (!range)
        {
            if (text->size() > k_MaxDocumentBytes)
            {
                Refuse(*document, "document exceeds the 4 MiB analysis limit; editor "
                                  "features are disabled for it");
                return;
            }
            document->m_Refused.clear();
            document->m_Text = *text;
            continue;
        }
        if (!document->m_Refused.empty())
        {
            continue; // incremental edits cannot restore a discarded state
        }
        const LineIndex k_Lines(document->m_Text);
        auto start = k_Lines.Offset(range->Get("start"), m_Utf8);
        auto end = k_Lines.Offset(range->Get("end"), m_Utf8);
        if (!start || !end || *start > *end)
        {
            Refuse(*document, "invalid content change range; reopen the document");
            return;
        }
        if (document->m_Text.size() - (*end - *start) + text->size() > k_MaxDocumentBytes)
        {
            Refuse(*document, "document exceeds the 4 MiB analysis limit; editor features "
                              "are disabled for it");
            return;
        }
        document->m_Text.replace(*start, *end - *start, *text);
    }
    if (document->m_Refused.empty() && OpenBytes() > k_MaxOpenBytes)
    {
        Refuse(*document, "open documents exceed the 64 MiB total limit");
    }
    MarkDependentsStale(document->m_Key);
}

void Server::DidClose(const Json& params)
{
    auto* document = Find(&params);
    if (!document)
    {
        return;
    }
    const auto k_Uri = document->m_Uri;
    const auto k_Key = document->m_Key;
    Invalidate(*document,
               true); // a running analysis of it stops; its result finds no document
    m_Documents.erase(k_Key);
    // D342: the open document active most recently takes over the prewarm.
    m_ActiveKey.clear();
    uint64_t latest = 0;
    for (const auto& [k_OtherKey, k_Other] : m_Documents)
    {
        if (k_Other.m_ActiveTick >= latest)
        {
            latest = k_Other.m_ActiveTick;
            m_ActiveKey = k_OtherKey;
        }
    }
    MarkDependentsStale(k_Key);
    Send(Notification("textDocument/publishDiagnostics",
                      Json::Object().Set("uri", Json::String(k_Uri)).Set("diagnostics", Json::Array())));
}

void Server::DidChangeConfiguration(const Json& params)
{
    // Hint switches the settings name apply at once; the client re-asks when it
    // supports it.
    if (ApplyHintSettings(params.Get("settings")) && m_HintRefresh)
    {
        Send(Json::Object()
                 .Set("jsonrpc", Json::String("2.0"))
                 .Set("id", Json::String("agni-inlay-hint-refresh-" + std::to_string(++m_HintRefreshes)))
                 .Set("method", Json::String("workspace/inlayHint/refresh")));
    }
    // Settings without a target keep the current one; an empty target selects the
    // host.
    const auto* name = TargetSetting(params.Get("settings"));
    if (!name)
    {
        return;
    }
    const auto* selected =
        name->empty() ? &ResolveDefaultTarget(NativeTools::BundledDefaultProfile()) : FindTarget(*name);
    if (!selected)
    {
        ShowMessage(1, "unknown Agni target profile '" + *name + "'; keeping '" + m_Target->m_Name + "'");
        return;
    }
    if (selected != m_Target)
    {
        m_Target = selected;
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
void Server::DidChangeWatchedFiles(const Json& params)
{
    const auto* changes = params.Get("changes");
    if (!changes || !changes->IsArray() || changes->Items().size() > k_MaxWatchedChanges)
    {
        ForgetManualUris();
        ForgetProjectContexts();
        ForgetBases();
        MarkAllStale();
        return;
    }
    bool manual = false;
    for (const auto& change : changes->Items())
    {
        const auto* uri = change.IsObject() ? change.StringAt("uri") : nullptr;
        const auto k_Path = uri ? UriPath(*uri) : std::nullopt;
        if (!k_Path)
        {
            continue;
        }
        // Only docs/manual/13-diagnostics.md is the chapter (D360); a same-named
        // file elsewhere is any other non-source change. D364: compared ignoring
        // ASCII case (a Windows client may report `Docs\Manual\...`).
        const auto k_Same = [](const Fs::path& part, std::string_view want)
        {
            const auto k_Text = part.string();
            return k_Text.size() == want.size() &&
                   std::equal(k_Text.begin(), k_Text.end(), want.begin(),
                              [](char a, char b)
                              {
                                  return std::tolower(static_cast<unsigned char>(a)) == b;
                              });
        };
        if (k_Same(k_Path->filename(), "13-diagnostics.md") && k_Same(k_Path->parent_path().filename(), "manual") &&
            k_Same(k_Path->parent_path().parent_path().filename(), "docs"))
        {
            manual = true;
            continue;
        }
        if (k_Same(k_Path->filename(), "agni-fmt.toml"))
        {
            continue; // Formatting reads the nearest settings on each request.
        }
        if (k_Same(k_Path->filename(), "agni-lint.toml"))
        {
            MarkAllStale(); // The graph and lockfile did not change.
            continue;
        }
        if (k_Path->extension() != ".agni")
        {
            ForgetManualUris();
            ForgetProjectContexts();
            ForgetBases();
            MarkAllStale();
            return;
        }
        MarkDependentsStale(PathKey(*k_Path), true);
    }
    if (manual)
    {
        ForgetManualUris();
        MarkAllStale(); // republish every document with its new links
    }
}

// Asks a client that supports it to report changes of sources, manifests and
// locks.
void Server::RegisterWatchers() const
{
    if (!m_WatchFiles)
    {
        return;
    }
    auto watchers = Json::Array();
    for (const auto* pattern : {"**/*.agni", "**/agni.toml", "**/agni.lock", "**/agni-lint.toml", "**/agni-fmt.toml",
                                "**/docs/manual/13-diagnostics.md"})
    {
        watchers.Push(Json::Object().Set("globPattern", Json::String(pattern)));
    }
    auto registration = Json::Object()
                            .Set("id", Json::String("agni-watched-files"))
                            .Set("method", Json::String("workspace/didChangeWatchedFiles"))
                            .Set("registerOptions", Json::Object().Set("watchers", std::move(watchers)));
    Send(Json::Object()
             .Set("jsonrpc", Json::String("2.0"))
             .Set("id", Json::String("agni-register-watchers"))
             .Set("method", Json::String("client/registerCapability"))
             .Set("params", Json::Object().Set("registrations", Json::Array().Push(std::move(registration)))));
}

// Everything a later request can observe of one analysis, ordered so that an
// incremental and a full analysis of the same text compare equal (D244). Shapes
// are compared by name and spellings: their creator unit may differ when the
// spellings agree (D242).
auto Server::DumpAnalysis(Document& document, const Json& params) -> Json
{
    std::shared_ptr<Analysis> analysis;
    const auto* full = params.Get("full");
    if (full && full->AsBoolean())
    {
        if (!document.m_Refused.empty())
        {
            return Json{};
        }
        const auto k_ExpectedGeneration = document.m_Generation;
        MakeRoom(document);
        if (m_Interrupted)
        {
            return Json{};
        }
        auto job = JobFor(document, document.SharedText(), false);
        job.m_Base.reset(); // detached: never a recheck, never installed
                            // (InFlight::probing)
        const auto k_Ticket = job.m_Ticket;
        m_InFlight = InFlight{k_Ticket, document.m_Key, k_ExpectedGeneration, true, false, job.m_Cancel};
        m_Worker.Submit(job);
        analysis = Await(k_Ticket);
        if (analysis)
        {
            analysis->m_Generation = k_ExpectedGeneration;
        }
    }
    else if (Current(document))
    {
        analysis = document.m_Analysis;
    }
    if (!analysis)
    {
        return Json{};
    }
    const PackageSpellingScope k_Spelling(analysis->m_Spellings);
    const auto k_Span = [](Span at)
    {
        return std::to_string(at.m_Start) + '-' + std::to_string(at.m_End);
    };
    const auto k_Sorted = [](std::vector<std::string> lines)
    {
        std::sort(lines.begin(), lines.end());
        auto out = Json::Array();
        for (auto& line : lines)
        {
            out.Push(Json::String(std::move(line)));
        }
        return out;
    };
    auto state = Json::Object();
    state.Set("version", Json::Number(analysis->m_Version))
        .Set("complete", Json::Boolean(analysis->m_Complete))
        .Set("diagnostics", Diagnostics(*analysis));
    std::vector<std::string> raw;
    std::vector<std::string> references;
    std::vector<std::string> imports;
    for (const auto& diagnostic : analysis->m_Source->m_Diagnostics)
    {
        raw.push_back(diagnostic.m_Code + ' ' + k_Span(diagnostic.m_Span) + ' ' + diagnostic.m_Message);
    }
    for (const auto& reference : analysis->m_Index.m_References)
    {
        references.push_back(std::to_string(static_cast<int>(reference.m_Kind)) + '|' + reference.m_File + '|' +
                             k_Span(reference.m_Span) + '|' + reference.m_Target + '|' +
                             k_Span(reference.m_Declaration) + '|' + reference.m_Detail);
    }
    for (const auto& [k_Path, k_At] : analysis->m_Imports)
    {
        imports.push_back(k_Path + ' ' + k_Span(k_At));
    }
    auto rawJson = Json::Array(); // report order matters (D202)
    for (auto& line : raw)
    {
        rawJson.Push(Json::String(std::move(line)));
    }
    state.Set("raw_diagnostics", std::move(rawJson))
        .Set("references", k_Sorted(std::move(references)))
        .Set("imports", k_Sorted(std::move(imports)));
    if (analysis->m_Program && !analysis->m_Program->m_Units.empty())
    {
        const auto& program = *analysis->m_Program;
        std::vector<std::string> units;
        std::vector<std::string> nominal;
        std::vector<std::string> layouts;
        std::vector<std::string> functions;
        std::vector<std::string> inactive;
        units.reserve(program.m_Units.size());
        for (const auto& unit : program.m_Units)
        {
            units.push_back(unit->m_Source->m_Path + ' ' + unit->m_Module.m_Name);
        }
        std::set<const Enumeration*> shapes;
        for (const auto& shape : program.m_ResultShapes)
        {
            shapes.insert(shape.get());
        }
        if (program.m_Structures)
        {
            for (const auto& [k_Key, k_Structure] : *program.m_Structures)
            {
                nominal.push_back("struct " + k_Key + ' ' + k_Structure->m_ModuleName);
            }
        }
        if (program.m_Enumerations)
        {
            for (const auto& [k_Key, k_Enumeration] : *program.m_Enumerations)
            {
                nominal.push_back(shapes.contains(k_Enumeration)
                                      ? "shape " + k_Key + ' ' + DisplayType(k_Enumeration->m_Type)
                                      : "enum " + k_Key + ' ' + k_Enumeration->m_ModuleName);
            }
        }
        if (program.m_NominalLayouts)
        {
            for (const auto& [k_Key, k_Layout] : *program.m_NominalLayouts)
            {
                layouts.push_back(k_Key + ' ' + std::to_string(k_Layout.m_Size) + ' ' +
                                  std::to_string(k_Layout.m_Align));
            }
        }
        const auto& root = *program.m_Units[0];
        for (const auto& function : root.m_Module.m_Functions)
        {
            std::string bits;
            for (const bool k_Replaces : function.m_ReplacesParameters)
            {
                bits += k_Replaces ? '1' : '0';
            }
            functions.push_back(DisplayFunction(function) + " replaces=" + bits);
        }
        inactive.reserve(root.m_InactiveSpans.size());
        for (const auto& at : root.m_InactiveSpans)
        {
            inactive.push_back(k_Span(at));
        }
        auto unitsJson = Json::Array(); // load order is part of the state
        for (auto& unit : units)
        {
            unitsJson.Push(Json::String(std::move(unit)));
        }
        state.Set("units", std::move(unitsJson))
            .Set("nominal", k_Sorted(std::move(nominal)))
            .Set("layouts", k_Sorted(std::move(layouts)))
            .Set("functions", k_Sorted(std::move(functions)))
            .Set("inactive", k_Sorted(std::move(inactive)))
            .Set("alias_result_positions", Json::Number(static_cast<int64_t>(program.m_AliasResultPositions)));
    }
    return Json::Object()
        .Set("state", std::move(state))
        .Set("document_version", Json::Number(analysis->m_Version))
        .Set("generation", Json::Number(static_cast<int64_t>(analysis->m_Generation)))
        .Set("incremental", Json::Boolean(analysis->m_Incremental))
        .Set("units_checked", Json::Number(static_cast<int64_t>(analysis->m_UnitsChecked)))
        .Set("fallback", Json::String(analysis->m_Fallback));
}

} // namespace Agni::Lsp
