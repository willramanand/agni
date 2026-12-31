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

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto Lowered(std::string text) -> std::string
{
    for (auto& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}
// D248 ranks: 0 exact, 1 prefix, 2 substring, 3 subsequence (ASCII case
// folded); none: no match.
auto MatchRank(const std::string& name, const std::string& query) -> std::optional<int>
{
    if (query.empty())
    {
        return 0;
    }
    const auto k_Folded = Lowered(name);
    if (k_Folded == query)
    {
        return 0;
    }
    if (k_Folded.starts_with(query))
    {
        return 1;
    }
    if (k_Folded.find(query) != std::string::npos)
    {
        return 2;
    }
    size_t at = 0;
    for (const char k_C : k_Folded)
    {
        if (at < query.size() && k_C == query[at])
        {
            ++at;
        }
    }
    return at == query.size() ? std::optional<int>(3) : std::nullopt;
}
// path_key needs a file-system call: once per distinct path string per request.
class Keys
{
    std::unordered_map<std::string, std::string> m_Keys;

public:
    auto operator()(const std::string& path) -> const std::string&
    {
        auto found = m_Keys.find(path);
        if (found == m_Keys.end())
        {
            found = m_Keys.emplace(path, PathKey(Fs::path(path))).first;
        }
        return found->second;
    }
};
// Line indexes per file key for one response.
class Lines
{
    std::unordered_map<std::string, std::unique_ptr<LineIndex>> m_Lines;

public:
    auto operator()(const std::string& key, const std::string& text) -> const LineIndex&
    {
        auto& slot = m_Lines[key];
        if (!slot)
        {
            slot = std::make_unique<LineIndex>(text);
        }
        return *slot;
    }
};
} // namespace
void Server::WorkspaceChanged()
{
    m_Catalog.reset();
    ++m_WorkspaceGeneration;
    // Never earlier than a backoff make_room set (D345): a change only debounces.
    m_WorkspaceReadyAt = std::max(m_WorkspaceReadyAt, std::chrono::steady_clock::now() + k_WorkspaceDebounce);
    if (m_InFlight && m_InFlight->m_Workspace)
    {
        m_InFlight->m_Cancel->store(true); // it read something that changed
    }
}
// D246: a build serves only the generation it was submitted at, and only while
// every open document is at the version it read (a second guard: every version
// change bumps the generation).
auto Server::WorkspaceFresh(const std::optional<RenameScope>& rename) const -> bool
{
    return m_Workspace && (!m_Workspace->m_Rename || m_Workspace->m_Rename == rename) && CurrentVersions(*m_Workspace);
}
auto Server::CatalogFresh() const -> bool
{
    return m_Catalog && CurrentVersions(*m_Catalog);
}
auto Server::CurrentVersions(const WorkspaceIndex& index) const -> bool
{
    if (index.m_Generation != m_WorkspaceGeneration || index.m_Versions.size() != m_Documents.size())
    {
        return false;
    }
    for (const auto& [k_Key, k_Document] : m_Documents)
    {
        const auto k_Found = index.m_Versions.find(k_Key);
        if (k_Found == index.m_Versions.end() || k_Found->second != k_Document.m_Version)
        {
            return false;
        }
    }
    return true;
}
void Server::SubmitWorkspace(bool background, const std::optional<RenameScope>& rename, bool catalog)
{
    auto job = std::make_shared<WorkspaceJob>();
    job->m_Rename = rename;
    job->m_Catalog = background || catalog;
    job->m_Folders = m_Folders;
    CollectOverlays(*job->m_Overlays);
    job->m_Target = m_Target;
    job->m_TestBuild = m_TestBuild;
    job->m_LanguageModeOverride = m_LanguageModeOverride;
    job->m_Generation = m_WorkspaceGeneration;
    for (const auto& [k_Key, k_Document] : m_Documents)
    {
        job->m_Versions.emplace(k_Key, k_Document.m_Version);
        const auto& live = k_Document.m_Analysis;
        if (!k_Document.m_Stale && live && live->m_Version == k_Document.m_Version &&
            live->m_Generation == k_Document.m_Generation && live->m_Complete && !live->m_SyntaxFailed &&
            live->m_Program && !live->m_Program->m_Units.empty() && live->m_Source && !live->m_OutsideRoots)
        {
            job->m_Live.emplace(k_Key, live);
        }
    }
    AnalysisJob work;
    work.m_Ticket = ++m_Tickets;
    job->m_Cancel = work.m_Cancel;
    work.m_Workspace = std::move(job);
    m_InFlight = InFlight{work.m_Ticket, "", m_WorkspaceGeneration, false, background, work.m_Cancel, true};
    m_Worker.Submit(work);
}
// The index for the current generation, built now when needed; the wait can be
// cancelled by the served request (D212). Null without folders or when this
// generation's build failed.
auto Server::CurrentWorkspace(const std::optional<RenameScope>& rename, bool catalog)
    -> std::shared_ptr<const WorkspaceIndex>
{
    if (m_Folders.empty() || m_Interrupted)
    {
        return nullptr;
    }
    for (;;)
    {
        if (WorkspaceFresh(rename))
        {
            return m_Workspace;
        }
        if (catalog && CatalogFresh())
        {
            return m_Catalog;
        }
        if (m_WorkspaceFailed == m_WorkspaceGeneration)
        {
            return nullptr;
        }
        // A cold rename must not queue behind an unrelated full background scan.
        if (m_InFlight && (!m_InFlight->m_Workspace || m_InFlight->m_Generation != m_WorkspaceGeneration ||
                           (rename && m_InFlight->m_Background)))
        {
            // Another job: a document analysis reruns later, an outdated build is
            // dropped.
            if (!m_InFlight->m_Probing && !m_InFlight->m_Workspace)
            {
                if (const auto k_Found = m_Documents.find(m_InFlight->m_Key); k_Found != m_Documents.end())
                {
                    k_Found->second.m_Stale = true;
                }
            }
            m_InFlight->m_Cancel->store(true);
            Await(m_InFlight->m_Ticket);
            if (m_Interrupted)
            {
                return nullptr;
            }
            continue;
        }
        if (!m_InFlight)
        {
            SubmitWorkspace(false, rename, catalog);
        }
        if (!m_InFlight)
        {
            return nullptr;
        }
        Await(m_InFlight->m_Ticket);
        if (m_Interrupted)
        {
            return nullptr;
        }
    }
}
// The background refresh (D246): with folders, an outdated index rebuilds once
// nothing changed for workspace_debounce; a failed generation waits for the
// next change.
auto Server::WorkspaceDue(std::chrono::steady_clock::time_point now,
                          std::optional<std::chrono::steady_clock::time_point>& deadline) const -> bool
{
    if (m_Folders.empty() || WorkspaceFresh() || CatalogFresh() || m_WorkspaceFailed == m_WorkspaceGeneration)
    {
        return false;
    }
    if (m_WorkspaceReadyAt <= now)
    {
        return true;
    }
    if (!deadline || m_WorkspaceReadyAt < *deadline)
    {
        deadline = m_WorkspaceReadyAt;
    }
    return false;
}
// initialize: workspaceFolders, else rootUri, else rootPath (file: URIs / paths
// only). `workspaceFolders: null` means no folder is open: nothing is indexed,
// no fallback.
void Server::SetFolders(const Json& params)
{
    std::vector<std::string> uris;
    std::optional<Fs::path> rootPath;
    const auto* list = params.Get("workspaceFolders");
    if (list && list->IsNull())
    {
        // no folder open
    }
    else if (list && list->IsArray())
    {
        for (const auto& folder : list->Items())
        {
            if (const auto* uri = folder.IsObject() ? folder.StringAt("uri") : nullptr)
            {
                uris.push_back(*uri);
            }
        }
    }
    else if (const auto* uri = params.StringAt("rootUri"))
    {
        uris.push_back(*uri);
    }
    else if (const auto* path = params.StringAt("rootPath"))
    {
        rootPath = Fs::path(*path);
    }
    std::vector<Fs::path> paths;
    for (const auto& uri : uris)
    {
        if (auto path = UriPath(uri))
        {
            paths.push_back(*path);
        }
    }
    if (rootPath)
    {
        paths.push_back(*rootPath);
    }
    m_Folders.clear();
    size_t dropped = 0;
    for (const auto& path : paths)
    {
        const auto k_Folder = NormalizeProjectPath(path);
        if (std::find(m_Folders.begin(), m_Folders.end(), k_Folder) != m_Folders.end())
        {
            continue;
        }
        if (m_Folders.size() == k_MaxWorkspaceFolders)
        {
            ++dropped;
            continue;
        }
        m_Folders.push_back(k_Folder);
    }
    if (dropped)
    {
        ShowMessage(2, "Agni language server: indexing the first " + std::to_string(k_MaxWorkspaceFolders) +
                           " workspace folders; " + std::to_string(dropped) + " more are not indexed");
    }
}
void Server::DidChangeWorkspaceFolders(const Json& params)
{
    const auto* event = params.Get("event");
    if (!event || !event->IsObject())
    {
        return;
    }
    const auto k_Each = [&](const char* name, auto&& action)
    {
        const auto* list = event->Get(name);
        if (!list || !list->IsArray())
        {
            return;
        }
        for (const auto& folder : list->Items())
        {
            const auto* uri = folder.IsObject() ? folder.StringAt("uri") : nullptr;
            if (const auto k_Path = uri ? UriPath(*uri) : std::nullopt)
            {
                action(NormalizeProjectPath(*k_Path));
            }
        }
    };
    k_Each("removed",
           [&](const Fs::path& folder)
           {
               std::erase(m_Folders, folder);
           });
    size_t dropped = 0;
    k_Each("added",
           [&](const Fs::path& folder)
           {
               if (std::find(m_Folders.begin(), m_Folders.end(), folder) != m_Folders.end())
               {
                   return;
               }
               if (m_Folders.size() == k_MaxWorkspaceFolders)
               {
                   ++dropped;
                   return;
               }
               m_Folders.push_back(folder);
           });
    if (dropped)
    {
        ShowMessage(2, "Agni language server: indexing the first " + std::to_string(k_MaxWorkspaceFolders) +
                           " workspace folders; " + std::to_string(dropped) + " more are not indexed");
    }
    WorkspaceChanged();
    if (m_Folders.empty())
    {
        m_Workspace.reset();
    }
}
// D247: every site of `found`'s declaration, from `analysis` (the document's
// current version) and `index` (same open versions, D246), sorted by (file key,
// span) without duplicates.
auto Server::DeclarationSites(const Analysis& analysis, const SymbolReference& found, bool includeDeclaration,
                              const WorkspaceIndex* index) const -> std::vector<Server::Site>
{
    Keys keys;
    const auto k_TargetKey = keys(found.m_Target);
    std::vector<Site> hits;
    std::unordered_map<std::string, const std::string*> texts;
    for (const auto& reference : analysis.m_Index.m_References)
    {
        if (reference.m_Declaration.m_Start != found.m_Declaration.m_Start ||
            reference.m_Declaration.m_End != found.m_Declaration.m_End || reference.m_Target.empty() ||
            keys(reference.m_Target) != k_TargetKey)
        {
            continue;
        }
        const auto& fileKey = keys(reference.m_File);
        const bool k_Declaration = fileKey == k_TargetKey &&
                                   reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
                                   reference.m_Span.m_End == reference.m_Declaration.m_End;
        if (k_Declaration && !includeDeclaration)
        {
            continue;
        }
        auto text = texts.find(reference.m_File);
        if (text == texts.end())
        {
            text = texts.emplace(reference.m_File, UnitText(analysis, reference.m_File)).first;
        }
        if (text->second)
        {
            hits.push_back({fileKey, reference.m_File, reference.m_Span, text->second});
        }
    }
    if (index)
    {
        if (const auto* sites = index->Sites(DeclarationIdentity(k_TargetKey, found.m_Declaration)))
        {
            for (const auto& site : *sites)
            {
                if (site.m_Declaration && !includeDeclaration)
                {
                    continue;
                }
                const auto& file = index->m_Files[site.m_File];
                hits.push_back({file.m_Key, file.m_Path, site.m_Span, file.m_Text.get()});
            }
        }
    }
    std::sort(hits.begin(), hits.end(),
              [](const Site& a, const Site& b)
              {
                  return std::tie(a.m_Key, a.m_Span.m_Start, a.m_Span.m_End) <
                         std::tie(b.m_Key, b.m_Span.m_Start, b.m_Span.m_End);
              });
    hits.erase(std::unique(hits.begin(), hits.end(),
                           [](const Site& a, const Site& b)
                           {
                               return a.m_Key == b.m_Key && a.m_Span.m_Start == b.m_Span.m_Start &&
                                      a.m_Span.m_End == b.m_Span.m_End;
                           }),
               hits.end());
    return hits;
}
auto Server::References(Document& document, const Json& params) -> Json
{
    if (auto ui = ProjectRequest(document, params, NavigationKind::References))
    {
        return std::move(*ui);
    }
    if (!Current(document))
    {
        return {};
    }
    const auto k_Analysis = document.m_Analysis; // held: waiting for the index may install another
    const LineIndex k_Here(k_Analysis->m_Source->m_Text);
    const auto k_Offset = k_Here.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    const auto k_Found = ResolveAt(*k_Analysis, *k_Offset);
    // IS1 C3: a requirement also lists every `fn T.m` meeting it (list,
    // statement, foreign).
    const auto k_Requirement = RequirementSites(*k_Analysis, *k_Offset, k_Found ? &*k_Found : nullptr);
    if (k_Requirement.empty() &&
        (!k_Found || k_Found->m_Target.empty() || k_Found->m_Declaration.m_End <= k_Found->m_Declaration.m_Start))
    {
        return {};
    }
    const auto* context = params.Get("context");
    const auto* flag = context && context->IsObject() ? context->Get("includeDeclaration") : nullptr;
    const bool k_IncludeDeclaration = flag && flag->AsBoolean();
    // As in rename, a local cannot have uses outside its defining item.
    const bool k_LocalOnly = k_Requirement.empty() && k_Found && k_Found->m_Kind == SymbolReference::Kind::Local &&
                             k_Analysis->m_Program && !k_Analysis->m_SyntaxFailed && k_Analysis->m_Complete &&
                             PathKey(Fs::path(k_Found->m_Target)) == document.m_Key;
    // A function query can share rename's dependency-closed index. Use
    // the defining spelling, not a caller's import alias. Requirements and
    // unresolved or incomplete programs still use the entire workspace.
    std::optional<RenameScope> scope;
    if (k_Requirement.empty() && k_Found && k_Found->m_Kind == SymbolReference::Kind::Function &&
        k_Analysis->m_Complete && !k_Analysis->m_SyntaxFailed)
    {
        const auto* text = UnitText(*k_Analysis, k_Found->m_Target);
        const auto k_Name = k_Found->m_Declaration;
        if (text && k_Name.m_Start < k_Name.m_End && k_Name.m_End <= text->size())
        {
            scope = RenameScope{PathKey(Fs::path(k_Found->m_Target)),
                                text->substr(k_Name.m_Start, k_Name.m_End - k_Name.m_Start)};
        }
    }
    // A direct-call rename accounts for every spelling and rejects aliases.
    // Reuse only after the checker has confirmed the exact same identity.
    std::shared_ptr<const WorkspaceIndex> index;
    if (scope && k_Found && !WorkspaceFresh(scope))
    {
        const auto k_Identity = DeclarationIdentity(scope->m_TargetKey, k_Found->m_Declaration);
        if (m_Workspace && m_Workspace->m_CallIdentity == k_Identity && WorkspaceFresh(m_Workspace->m_Rename))
        {
            index = m_Workspace;
        }
        else if (auto projected = CallIndex(document, params); projected && projected->m_CallIdentity == k_Identity)
        {
            index = std::move(projected);
        }
    }
    const auto k_Index = k_LocalOnly ? nullptr : index ? index : CurrentWorkspace(scope);
    if (m_Interrupted)
    {
        return {};
    }
    std::vector<Site> hits;
    if (k_Found && !k_Found->m_Target.empty() && k_Found->m_Declaration.m_End > k_Found->m_Declaration.m_Start)
    {
        hits = DeclarationSites(*k_Analysis, *k_Found, k_IncludeDeclaration, k_Index.get());
    }
    for (size_t i = 0; i < k_Requirement.size(); ++i)
    {
        const auto& where = k_Requirement[i];
        const auto k_Key = PathKey(Fs::path(where.m_File));
        const auto* text = UnitText(*k_Analysis, where.m_File);
        const bool k_Seen = std::any_of(hits.begin(), hits.end(),
                                        [&](const Site& hit)
                                        {
                                            return hit.m_Key == k_Key && hit.m_Span.m_Start == where.m_Bytes.m_Start;
                                        });
        if (!text || k_Seen || (i == 0 && !k_IncludeDeclaration))
        {
            continue; // [0] = the requirement's own declaration
        }
        hits.push_back({k_Key, where.m_File, where.m_Bytes, text});
    }
    if (hits.size() > k_MaxReferences)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, "textDocument/references: " + std::to_string(hits.size()) + " results, showing the first " +
                           std::to_string(k_MaxReferences));
        hits.resize(k_MaxReferences);
    }
    Lines lines;
    auto result = Json::Array();
    for (const auto& hit : hits)
    {
        auto uri = PathUri(Fs::path(hit.m_Path));
        if (const auto k_Open = m_Documents.find(hit.m_Key); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
        }
        result.Push(Json::Object()
                        .Set("uri", Json::String(std::move(uri)))
                        .Set("range", lines(hit.m_Key, *hit.m_Text).Range(hit.m_Span, m_Utf8)));
    }
    return result;
}
// D261, D282: the cursor on the `&` / `&mut` of a borrow highlights the loan's
// region: the borrow itself and every read of a holder that keeps it live (Read
// for a shared loan, Write for an exclusive one). Facts come from the last full
// borrow check; none -> the symbol highlight.
auto Server::LoanRegion(const Analysis& analysis, size_t offset, const LineIndex& lines) -> std::optional<Json>
{
    const auto& text = analysis.m_Source->m_Text;
    const auto& tokens = analysis.m_Layout.m_Tokens;
    // The end of the borrow operator at `start`: `&`, or through the `mut` token
    // of `&mut` /
    // `& mut` (parser tokens, so spacing between them does not matter).
    const auto k_OperatorEnd = [&](size_t start, bool exclusive)
    {
        const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                               [&](const Token& token)
                                               {
                                                   return token.m_Span.m_Start < start;
                                               });
        if (k_At == tokens.end() || k_At->m_Span.m_Start != start)
        {
            return start + 1;
        }
        if (exclusive && k_At + 1 != tokens.end() && k_At[1].m_Kind == Token::Kind::Word && k_At[1].m_Text == "mut")
        {
            return k_At[1].m_Span.m_End;
        }
        return k_At->m_Span.m_End;
    };
    std::vector<Span> spans;
    bool mut = false;
    for (const auto& loan : analysis.m_Facts.m_Loans)
    {
        const auto k_Start = loan.m_Taken.m_Start;
        if (loan.m_Source->m_Path != analysis.m_Source->m_Path || k_Start >= text.size() || text[k_Start] != '&')
        {
            continue; // an implicit borrow of an argument has no `&` to point at
        }
        if (offset < k_Start || offset >= k_OperatorEnd(k_Start, loan.m_Mut))
        { // `&mut` / `&`
            continue;
        }
        mut = mut || loan.m_Mut;
        spans.push_back(loan.m_Taken);
        spans.insert(spans.end(), loan.m_Live.begin(), loan.m_Live.end());
    }
    if (spans.empty())
    {
        return std::nullopt;
    }
    std::sort(spans.begin(), spans.end(),
              [](Span a, Span b)
              {
                  return std::tie(a.m_Start, a.m_End) < std::tie(b.m_Start, b.m_End);
              });
    spans.erase(std::unique(spans.begin(), spans.end(),
                            [](Span a, Span b)
                            {
                                return a.m_Start == b.m_Start && a.m_End == b.m_End;
                            }),
                spans.end());
    if (spans.size() > k_MaxReferences)
    {
        spans.resize(k_MaxReferences);
    }
    auto result = Json::Array();
    for (const auto k_Span : spans)
    {
        result.Push(Json::Object()
                        .Set("range", lines.Range(k_Span, m_Utf8))
                        .Set("kind", Json::Number(mut ? 3 : 2))); // Write / Read
    }
    return result;
}
// The document's own sites of the declaration under the cursor (its analysis
// only).
auto Server::DocumentHighlight(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    if (auto region = LoanRegion(*analysis, *k_Offset, k_Lines))
    {
        return std::move(*region);
    }
    const auto k_Found = ResolveAt(*analysis, *k_Offset);
    if (!k_Found || k_Found->m_Target.empty() || k_Found->m_Declaration.m_End <= k_Found->m_Declaration.m_Start)
    {
        return {};
    }
    Keys keys;
    const auto k_TargetKey = keys(k_Found->m_Target);
    std::vector<Span> spans;
    for (const auto& reference : analysis->m_Index.m_References)
    {
        if (reference.m_File == analysis->m_Source->m_Path &&
            reference.m_Declaration.m_Start == k_Found->m_Declaration.m_Start &&
            reference.m_Declaration.m_End == k_Found->m_Declaration.m_End && !reference.m_Target.empty() &&
            keys(reference.m_Target) == k_TargetKey)
        {
            spans.push_back(reference.m_Span);
        }
    }
    std::sort(spans.begin(), spans.end(),
              [](Span a, Span b)
              {
                  return std::tie(a.m_Start, a.m_End) < std::tie(b.m_Start, b.m_End);
              });
    spans.erase(std::unique(spans.begin(), spans.end(),
                            [](Span a, Span b)
                            {
                                return a.m_Start == b.m_Start && a.m_End == b.m_End;
                            }),
                spans.end());
    if (spans.size() > k_MaxReferences)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, "textDocument/documentHighlight: " + std::to_string(spans.size()) +
                           " results, showing the first " + std::to_string(k_MaxReferences));
        spans.resize(k_MaxReferences);
    }
    auto result = Json::Array();
    for (const auto k_Span : spans)
    {
        result.Push(Json::Object().Set("range", k_Lines.Range(k_Span, m_Utf8)).Set("kind", Json::Number(1))); // Text
    }
    return result;
}
// D248: declarations under the folders whose name matches the query, best rank
// first.
auto Server::WorkspaceSymbols(const Json& params) -> Json
{
    const auto k_Query = Lowered(*params.StringAt("query"));
    const auto k_Index = CurrentWorkspace(std::nullopt, true);
    if (m_Interrupted)
    {
        return {};
    }
    auto result = Json::Array();
    if (!k_Index)
    {
        return result;
    }
    std::vector<std::pair<int, size_t>> matches;
    for (size_t i = 0; i < k_Index->m_Symbols.size(); ++i)
    {
        if (const auto k_Rank = MatchRank(k_Index->m_Symbols[i].m_Name, k_Query))
        {
            matches.emplace_back(*k_Rank, i);
        }
    }
    const auto& symbols = k_Index->m_Symbols;
    std::sort(matches.begin(), matches.end(),
              [&](const auto& a, const auto& b)
              {
                  const auto& x = symbols[a.second];
                  const auto& y = symbols[b.second];
                  return std::tie(a.first, x.m_Name, x.m_Container, k_Index->m_Files[x.m_File].m_Key,
                                  x.m_Span.m_Start) <
                         std::tie(b.first, y.m_Name, y.m_Container, k_Index->m_Files[y.m_File].m_Key, y.m_Span.m_Start);
              });
    if (matches.size() > k_MaxWorkspaceSymbols)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, "workspace/symbol: " + std::to_string(matches.size()) + " results, showing the first " +
                           std::to_string(k_MaxWorkspaceSymbols));
        matches.resize(k_MaxWorkspaceSymbols);
    }
    Lines lines;
    for (const auto& [k_Rank, k_I] : matches)
    {
        (void)k_Rank;
        const auto& symbol = symbols[k_I];
        const auto& file = k_Index->m_Files[symbol.m_File];
        auto uri = PathUri(Fs::path(file.m_Path));
        if (const auto k_Open = m_Documents.find(file.m_Key); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
        }
        result.Push(
            Json::Object()
                .Set("name", Json::String(symbol.m_Name))
                .Set("kind", Json::Number(symbol.m_Kind))
                .Set("location", Json::Object()
                                     .Set("uri", Json::String(std::move(uri)))
                                     .Set("range", lines(file.m_Key, *file.m_Text).Range(symbol.m_Span, m_Utf8)))
                .Set("containerName", Json::String(symbol.m_Container)));
    }
    return result;
}
} // namespace Agni::Lsp
