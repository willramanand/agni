// Call hierarchy (history.md#editor-tooling-r3 R3c.6, D254):
// textDocument/prepareCallHierarchy, callHierarchy/incomingCalls and
// callHierarchy/outgoingCalls over the workspace index. An item the client
// sends back is re-resolved from its uri + selectionRange against the index
// (its `data` is never read, Security); a call is any reference site to a
// function or method that lies inside another function's declaration. Results
// are capped at max_call_hierarchy_calls.
#include "lsp/FeaturesHierarchy.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Workspace.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

auto CallHierarchySymbolKind(const Function& function) -> int
{
    if (!function.m_DestructorTarget.empty() || function.m_Name.find('.') != std::string::npos)
    {
        return 6; // Method
    }
    return 12; // Function
}

auto CallHierarchySymbolName(const Function& function) -> std::string
{
    if (function.m_Test)
    {
        return "test \"" + function.m_TestName + "\"";
    }
    if (!function.m_DestructorTarget.empty())
    {
        return "drop";
    }
    if (const auto k_Dot = function.m_Name.rfind('.'); k_Dot != std::string::npos)
    {
        return function.m_Name.substr(k_Dot + 1);
    }
    return function.m_Name;
}

auto CallHierarchySelectionSpan(const Unit& unit, const Function& function) -> Span
{
    if (!unit.m_Source)
    {
        return {};
    }
    if (function.m_Test)
    {
        const auto k_Start = function.m_Span.m_Start;
        const auto k_End = std::min(k_Start + 4, unit.m_Source->m_Text.size());
        return {k_Start, k_End};
    }
    return Describe(unit, function).m_Declaration;
}

namespace
{
auto Callable(const WorkspaceIndex::Symbol& symbol) -> bool
{
    return (symbol.m_Kind == 12 || symbol.m_Kind == 6) && symbol.m_Extent.m_End > symbol.m_Extent.m_Start;
}
auto Inside(Span outer, Span inner) -> bool
{
    return outer.m_Start <= inner.m_Start && inner.m_End <= outer.m_End;
}
auto SameSpan(Span a, Span b) -> bool
{
    return a.m_Start == b.m_Start && a.m_End == b.m_End;
}
struct LocalCallable
{
    std::string m_Name;
    std::string m_Detail;
    std::string m_FilePath;
    std::string m_FileKey;
    std::shared_ptr<const std::string> m_Text;
    int m_Kind = 12;
    Span m_Extent;
    Span m_Selection;
};
auto BuildContainerName(const Unit& unit, const Function& function) -> std::string
{
    auto container = DisplayName(unit.m_Module.m_Name);
    if (!function.m_DestructorTarget.empty())
    {
        return container.empty() ? function.m_DestructorTarget : container + "::" + function.m_DestructorTarget;
    }
    if (const auto k_Dot = function.m_Name.rfind('.'); k_Dot != std::string::npos)
    {
        const auto k_Owner = function.m_Name.substr(0, k_Dot);
        return container.empty() ? k_Owner : container + "::" + k_Owner;
    }
    return container;
}
// Collect all callables and reference sites from open documents' analyses
// (used when no workspace folder is open, or to supplement test/destructor
// callers that WorkspaceIndex skips).
struct LocalGraph
{
    std::vector<LocalCallable> m_Callables;
    std::map<std::string, size_t> m_ByIdentity;
    std::unordered_map<std::string, std::vector<IntervalIndex::Entry>> m_FileEntries;
    mutable std::unordered_map<std::string, IntervalIndex> m_FileIndex;
    std::vector<std::tuple<std::string, std::string, Span, std::string, Span, const std::string*>> m_Refs;
    // (callerFileKey, callerPath, callSpan, calleeIdentity, declSpan, text)
    std::map<std::string, std::string> m_KeyCache;

    auto KeyOf(const std::string& path) -> const std::string&
    {
        auto it = m_KeyCache.find(path);
        if (it == m_KeyCache.end())
        {
            it = m_KeyCache.emplace(path, PathKey(Fs::path(path))).first;
        }
        return it->second;
    }
    void AddProgram(const Analysis& analysis)
    {
        if (!analysis.m_Program || !analysis.m_Source)
        {
            return;
        }
        std::unordered_map<std::string, const std::string*> unitTexts;
        std::unordered_map<std::string, std::shared_ptr<const std::string>> ownedTexts;
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (!unit || !unit->m_Source)
            {
                continue;
            }
            const auto& path = unit->m_Source->m_Path;
            const auto& key = KeyOf(path);
            auto textPtr = std::make_shared<const std::string>(unit->m_Source->m_Text);
            ownedTexts.try_emplace(key, textPtr);
            unitTexts.try_emplace(key, textPtr.get());
            for (const auto& fn : unit->m_Module.m_Functions)
            {
                if (fn.m_Closure || fn.m_Instance || fn.m_Placeholder || fn.m_Span.m_End <= fn.m_Span.m_Start)
                {
                    continue;
                }
                const auto k_Sel = CallHierarchySelectionSpan(*unit, fn);
                if (k_Sel.m_End <= k_Sel.m_Start)
                {
                    continue;
                }
                const auto k_Id = DeclarationIdentity(key, k_Sel);
                if (m_ByIdentity.contains(k_Id))
                {
                    continue;
                }
                LocalCallable entry;
                entry.m_Name = CallHierarchySymbolName(fn);
                entry.m_Detail = BuildContainerName(*unit, fn);
                entry.m_FilePath = path;
                entry.m_FileKey = key;
                entry.m_Text = textPtr;
                entry.m_Kind = CallHierarchySymbolKind(fn);
                entry.m_Extent = fn.m_Span;
                entry.m_Selection = k_Sel;
                const size_t k_Index = m_Callables.size();
                m_ByIdentity.emplace(k_Id, k_Index);
                m_FileEntries[key].push_back({entry.m_Extent.m_Start, entry.m_Extent.m_End, k_Index});
                m_FileIndex.erase(key);
                m_Callables.push_back(std::move(entry));
            }
        }
        for (const auto& ref : analysis.m_Index.m_References)
        {
            if (ref.m_Target.empty() || ref.m_Declaration.m_End <= ref.m_Declaration.m_Start ||
                ref.m_Span.m_End <= ref.m_Span.m_Start)
            {
                continue;
            }
            if (ref.m_Kind != SymbolReference::Kind::Function && ref.m_Kind != SymbolReference::Kind::Method)
            {
                continue;
            }
            const auto& fileKey = KeyOf(ref.m_File);
            const auto& targetKey = KeyOf(ref.m_Target);
            if (fileKey == targetKey && SameSpan(ref.m_Span, ref.m_Declaration))
            {
                continue;
            }
            const auto k_TextIt = unitTexts.find(fileKey);
            const std::string* fileText = k_TextIt != unitTexts.end() ? k_TextIt->second : nullptr;
            m_Refs.emplace_back(fileKey, ref.m_File, ref.m_Span, DeclarationIdentity(targetKey, ref.m_Declaration),
                                ref.m_Declaration, fileText);
        }
    }
    [[nodiscard]]
    auto Enclosing(const std::string& fileKey, Span span) const -> std::optional<size_t>
    {
        auto indexIt = m_FileIndex.find(fileKey);
        if (indexIt == m_FileIndex.end())
        {
            const auto k_EntriesIt = m_FileEntries.find(fileKey);
            if (k_EntriesIt == m_FileEntries.end())
            {
                return std::nullopt;
            }
            indexIt = m_FileIndex.emplace(fileKey, IntervalIndex(k_EntriesIt->second)).first;
        }
        std::optional<size_t> best;
        // IntervalIndex::Containing returns ascending original indices, matching
        // the linear scan's innermost selection and tie-breaking order (CR-256).
        for (const size_t k_Id : indexIt->second.Containing(span.m_Start))
        {
            const auto& c = m_Callables[k_Id];
            if (!Inside(c.m_Extent, span))
            {
                continue;
            }
            if (!best || Inside(m_Callables[*best].m_Extent, c.m_Extent))
            {
                best = k_Id;
            }
        }
        return best;
    }
};
class WorkspaceEnclosingIndex
{
    const WorkspaceIndex& m_Index;
    std::unordered_map<uint32_t, std::vector<IntervalIndex::Entry>> m_Entries;
    std::unordered_map<uint32_t, IntervalIndex> m_Built;

public:
    explicit WorkspaceEnclosingIndex(const WorkspaceIndex& index, std::optional<uint32_t> onlyFile = std::nullopt)
        : m_Index(index)
    {
        for (size_t i = 0; i < index.m_Symbols.size(); ++i)
        {
            const auto& symbol = index.m_Symbols[i];
            if (!Callable(symbol) || (onlyFile && symbol.m_File != *onlyFile))
            {
                continue;
            }
            m_Entries[symbol.m_File].push_back({symbol.m_Extent.m_Start, symbol.m_Extent.m_End, i});
        }
    }
    auto Enclosing(uint32_t file, Span span) -> std::optional<size_t>
    {
        auto builtIt = m_Built.find(file);
        if (builtIt == m_Built.end())
        {
            const auto k_EntriesIt = m_Entries.find(file);
            if (k_EntriesIt == m_Entries.end())
            {
                return std::nullopt;
            }
            builtIt = m_Built.emplace(file, IntervalIndex(std::move(k_EntriesIt->second))).first;
            m_Entries.erase(k_EntriesIt);
        }
        std::optional<size_t> best;
        // Ascending original indices preserve exact innermost + tie order (CR-256).
        for (const size_t k_Id : builtIt->second.Containing(span.m_Start))
        {
            const auto& symbol = m_Index.m_Symbols[k_Id];
            if (!Inside(symbol.m_Extent, span))
            {
                continue;
            }
            if (!best || Inside(m_Index.m_Symbols[*best].m_Extent, symbol.m_Extent))
            {
                best = k_Id;
            }
        }
        return best;
    }
};
} // namespace

auto Server::PrepareCallHierarchy(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Source)
    {
        return {};
    }
    const LineIndex k_Here(analysis->m_Source->m_Text);
    const auto k_Offset = k_Here.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    const auto k_MakeItem = [&](const std::string& name, int kind, const std::string& detail,
                                const std::string& filePath, const std::string& fileKey, const std::string& fileText,
                                Span extent, Span selection) -> Json
    {
        const LineIndex k_Lines(fileText);
        auto uri = PathUri(Fs::path(filePath));
        if (const auto k_Open = m_Documents.find(fileKey); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
        }
        return Json::Array().Push(Json::Object()
                                      .Set("name", Json::String(name))
                                      .Set("kind", Json::Number(kind))
                                      .Set("detail", Json::String(detail))
                                      .Set("uri", Json::String(std::move(uri)))
                                      .Set("range", k_Lines.Range(extent, m_Utf8))
                                      .Set("selectionRange", k_Lines.Range(selection, m_Utf8)));
    };
    const auto k_Found = ResolveAt(*analysis, *k_Offset);
    if (k_Found && !k_Found->m_Target.empty() && k_Found->m_Declaration.m_End > k_Found->m_Declaration.m_Start)
    {
        const auto k_TargetKey = PathKey(Fs::path(k_Found->m_Target));
        if (const auto k_Index = CurrentWorkspace())
        {
            for (const auto& symbol : k_Index->m_Symbols)
            {
                const auto& file = k_Index->m_Files[symbol.m_File];
                if (Callable(symbol) && file.m_Text && file.m_Key == k_TargetKey &&
                    SameSpan(symbol.m_Span, k_Found->m_Declaration))
                {
                    return k_MakeItem(symbol.m_Name, symbol.m_Kind, symbol.m_Container, file.m_Path, file.m_Key,
                                      *file.m_Text, symbol.m_Extent, symbol.m_Span);
                }
            }
        }
        if (analysis->m_Program)
        {
            if (const auto k_Target = FunctionAt(*analysis->m_Program, *k_Found);
                k_Target && k_Target->m_Owner && k_Target->m_Owner->m_Source && k_Target->m_Function)
            {
                const auto& owner = *k_Target->m_Owner;
                const auto& fn = *k_Target->m_Function;
                const auto k_Sel = CallHierarchySelectionSpan(owner, fn);
                if (k_Sel.m_End > k_Sel.m_Start && fn.m_Span.m_End > fn.m_Span.m_Start)
                {
                    return k_MakeItem(CallHierarchySymbolName(fn), CallHierarchySymbolKind(fn),
                                      BuildContainerName(owner, fn), owner.m_Source->m_Path,
                                      PathKey(Fs::path(owner.m_Source->m_Path)), owner.m_Source->m_Text, fn.m_Span,
                                      k_Sel);
                }
            }
        }
    }
    // Also support preparing directly on a `test "..."` keyword or `drop fn` header.
    if (analysis->m_Program)
    {
        for (const auto& unit : analysis->m_Program->m_Units)
        {
            if (!unit || !unit->m_Source ||
                PathKey(Fs::path(unit->m_Source->m_Path)) != PathKey(Fs::path(analysis->m_Source->m_Path)))
            {
                continue;
            }
            for (const auto& fn : unit->m_Module.m_Functions)
            {
                if (fn.m_Closure || fn.m_Instance || fn.m_Placeholder)
                {
                    continue;
                }
                const auto k_Sel = CallHierarchySelectionSpan(*unit, fn);
                if (k_Sel.m_End > k_Sel.m_Start && k_Sel.m_Start <= *k_Offset && *k_Offset <= k_Sel.m_End)
                {
                    const auto k_Key = PathKey(Fs::path(unit->m_Source->m_Path));
                    return k_MakeItem(CallHierarchySymbolName(fn), CallHierarchySymbolKind(fn),
                                      BuildContainerName(*unit, fn), unit->m_Source->m_Path, k_Key,
                                      unit->m_Source->m_Text, fn.m_Span, k_Sel);
                }
            }
        }
    }
    return {};
}

auto Server::CallHierarchy(const Json& params, bool incoming) -> Json
{
    auto result = Json::Array();
    const auto* item = params.Get("item");
    const auto k_Path = UriPath(*item->StringAt("uri"));
    if (!k_Path)
    {
        return result;
    }
    const auto k_Key = PathKey(*k_Path);
    const auto k_Index = CurrentWorkspace();
    // Helper to build a CallHierarchyItem JSON object from raw fields.
    const auto k_ItemJson = [&](const std::string& name, int kind, const std::string& detail,
                                const std::string& filePath, const std::string& fileKey, const LineIndex& symbolLines,
                                Span extent, Span selection) -> Json
    {
        auto uri = PathUri(Fs::path(filePath));
        if (const auto k_Open = m_Documents.find(fileKey); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
        }
        return Json::Object()
            .Set("name", Json::String(name))
            .Set("kind", Json::Number(kind))
            .Set("detail", Json::String(detail))
            .Set("uri", Json::String(std::move(uri)))
            .Set("range", symbolLines.Range(extent, m_Utf8))
            .Set("selectionRange", symbolLines.Range(selection, m_Utf8));
    };

    struct AggregatedCall
    {
        std::string m_Name;
        int m_Kind = 12;
        std::string m_Detail;
        std::string m_FilePath;
        std::string m_FileKey;
        std::shared_ptr<const std::string> m_Text;
        Span m_Extent;
        Span m_Selection;
        std::vector<std::tuple<std::string, Span, std::shared_ptr<const std::string>>> m_FromSites;
    };
    std::map<std::string, AggregatedCall> aggregated;
    std::set<std::tuple<std::string, std::string, size_t, size_t>> seenSite;

    std::optional<std::string> subjectIdentity;
    std::optional<Span> subjectExtent;

    if (k_Index)
    {
        std::optional<uint32_t> fileId;
        for (uint32_t i = 0; i < k_Index->m_Files.size() && !fileId; ++i)
        {
            if (k_Index->m_Files[i].m_Key == k_Key)
            {
                fileId = i;
            }
        }
        if (fileId && k_Index->m_Files[*fileId].m_Text)
        {
            const auto k_At =
                LineIndex(*k_Index->m_Files[*fileId].m_Text).Offset(item->Get("selectionRange")->Get("start"), m_Utf8);
            std::optional<size_t> subject;
            for (size_t i = 0; i < k_Index->m_Symbols.size() && k_At && !subject; ++i)
            {
                const auto& symbol = k_Index->m_Symbols[i];
                if (Callable(symbol) && symbol.m_File == *fileId && symbol.m_Span.m_Start <= *k_At &&
                    *k_At <= symbol.m_Span.m_End)
                {
                    subject = i;
                }
            }
            if (subject)
            {
                const auto& picked = k_Index->m_Symbols[*subject];
                const auto k_IdentityOf = [&](const WorkspaceIndex::Symbol& symbol)
                {
                    return DeclarationIdentity(k_Index->m_Files[symbol.m_File].m_Key, symbol.m_Span);
                };
                subjectIdentity = k_IdentityOf(picked);
                subjectExtent = picked.m_Extent;
                const auto k_AddEdge = [&](const WorkspaceIndex::Symbol& other, const WorkspaceIndex::Site& site)
                {
                    const auto k_OtherId = k_IdentityOf(other);
                    const auto& siteFile = k_Index->m_Files[site.m_File];
                    if (!siteFile.m_Text)
                    {
                        return;
                    }
                    if (!seenSite.emplace(k_OtherId, siteFile.m_Key, site.m_Span.m_Start, site.m_Span.m_End).second)
                    {
                        return;
                    }
                    auto& slot = aggregated[k_OtherId];
                    if (slot.m_Name.empty())
                    {
                        const auto& otherFile = k_Index->m_Files[other.m_File];
                        if (!otherFile.m_Text)
                        {
                            aggregated.erase(k_OtherId);
                            return;
                        }
                        slot.m_Name = other.m_Name;
                        slot.m_Kind = other.m_Kind;
                        slot.m_Detail = other.m_Container;
                        slot.m_FilePath = otherFile.m_Path;
                        slot.m_FileKey = otherFile.m_Key;
                        slot.m_Text = otherFile.m_Text;
                        slot.m_Extent = other.m_Extent;
                        slot.m_Selection = other.m_Span;
                    }
                    slot.m_FromSites.emplace_back(siteFile.m_Key, site.m_Span, siteFile.m_Text);
                };
                if (incoming)
                {
                    if (const auto* sites = k_Index->Sites(*subjectIdentity))
                    {
                        WorkspaceEnclosingIndex enclosing(*k_Index);
                        for (const auto& site : *sites)
                        {
                            if (site.m_Declaration)
                            {
                                continue;
                            }
                            if (const auto k_Caller = enclosing.Enclosing(site.m_File, site.m_Span))
                            {
                                k_AddEdge(k_Index->m_Symbols[*k_Caller], site);
                            }
                        }
                    }
                }
                else
                {
                    WorkspaceEnclosingIndex enclosing(*k_Index, picked.m_File);
                    std::unordered_map<std::string, size_t> callables;
                    for (size_t i = 0; i < k_Index->m_Symbols.size(); ++i)
                    {
                        if (Callable(k_Index->m_Symbols[i]))
                        {
                            callables.emplace(k_IdentityOf(k_Index->m_Symbols[i]), i);
                        }
                    }
                    for (const auto& [k_Identity, k_Sites] : k_Index->m_References)
                    {
                        const auto k_Callee = callables.find(k_Identity);
                        if (k_Callee == callables.end())
                        {
                            continue;
                        }
                        for (const auto& site : k_Sites)
                        {
                            if (!site.m_Declaration && site.m_File == picked.m_File &&
                                Inside(picked.m_Extent, site.m_Span) &&
                                enclosing.Enclosing(site.m_File, site.m_Span) == subject)
                            {
                                k_AddEdge(k_Index->m_Symbols[k_Callee->second], site);
                            }
                        }
                    }
                }
            }
        }
    }

    // Supplement with open-document analyses (handles single-file/no-folder mode,
    // `test` declarations, destructors, and unindexed open files).
    LocalGraph graph;
    for (const auto& [k_DocKey, k_Doc] : m_Documents)
    {
        (void)k_DocKey;
        if (k_Doc.m_Analysis && k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            graph.AddProgram(*k_Doc.m_Analysis);
        }
    }
    if (!subjectIdentity)
    {
        for (const auto& c : graph.m_Callables)
        {
            if (c.m_FileKey != k_Key || !c.m_Text)
            {
                continue;
            }
            const auto k_At = LineIndex(*c.m_Text).Offset(item->Get("selectionRange")->Get("start"), m_Utf8);
            if (k_At && c.m_Selection.m_Start <= *k_At && *k_At <= c.m_Selection.m_End)
            {
                subjectIdentity = DeclarationIdentity(c.m_FileKey, c.m_Selection);
                subjectExtent = c.m_Extent;
                break;
            }
        }
    }
    if (subjectIdentity)
    {
        const auto k_AddLocal = [&](const LocalCallable& other, const std::string& siteFileKey, Span siteSpan,
                                    const std::shared_ptr<const std::string>& siteText)
        {
            if (!other.m_Text || !siteText)
            {
                return;
            }
            const auto k_OtherId = DeclarationIdentity(other.m_FileKey, other.m_Selection);
            if (!seenSite.emplace(k_OtherId, siteFileKey, siteSpan.m_Start, siteSpan.m_End).second)
            {
                return;
            }
            auto& slot = aggregated[k_OtherId];
            if (slot.m_Name.empty())
            {
                slot.m_Name = other.m_Name;
                slot.m_Kind = other.m_Kind;
                slot.m_Detail = other.m_Detail;
                slot.m_FilePath = other.m_FilePath;
                slot.m_FileKey = other.m_FileKey;
                slot.m_Text = other.m_Text;
                slot.m_Extent = other.m_Extent;
                slot.m_Selection = other.m_Selection;
            }
            slot.m_FromSites.emplace_back(siteFileKey, siteSpan, siteText);
        };
        for (const auto& [k_RefFileKey, k_RefFilePath, k_RefSpan, k_CalleeId, k_DeclSpan, k_RefText] : graph.m_Refs)
        {
            (void)k_RefFilePath;
            (void)k_DeclSpan;
            (void)k_RefText;
            const auto k_Caller = graph.Enclosing(k_RefFileKey, k_RefSpan);
            const auto k_CalleeIt = graph.m_ByIdentity.find(k_CalleeId);
            if (!k_Caller || k_CalleeIt == graph.m_ByIdentity.end())
            {
                continue;
            }
            const auto& caller = graph.m_Callables[*k_Caller];
            const auto& callee = graph.m_Callables[k_CalleeIt->second];
            if (incoming)
            {
                if (k_CalleeId == *subjectIdentity)
                {
                    k_AddLocal(caller, caller.m_FileKey, k_RefSpan, caller.m_Text);
                }
            }
            else
            {
                const auto k_CallerId = DeclarationIdentity(caller.m_FileKey, caller.m_Selection);
                if (k_CallerId == *subjectIdentity && (!subjectExtent || Inside(*subjectExtent, k_RefSpan)))
                {
                    k_AddLocal(callee, caller.m_FileKey, k_RefSpan, caller.m_Text);
                }
            }
        }
    }

    if (aggregated.size() > k_MaxCallHierarchyCalls)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, std::string(incoming ? "callHierarchy/incomingCalls" : "callHierarchy/outgoingCalls") + ": " +
                           std::to_string(aggregated.size()) + " results, showing the first " +
                           std::to_string(k_MaxCallHierarchyCalls));
    }
    std::map<std::string, std::unique_ptr<LineIndex>> lines;
    const auto k_LinesOf = [&](const std::string& fileKey, const std::string& text) -> const LineIndex&
    {
        auto& slot = lines[fileKey];
        if (!slot)
        {
            slot = std::make_unique<LineIndex>(text);
        }
        return *slot;
    };
    size_t emitted = 0;
    for (auto& [k_OtherId, call] : aggregated)
    {
        (void)k_OtherId;
        if (emitted++ >= k_MaxCallHierarchyCalls)
        {
            break;
        }
        const auto& symbolLines = k_LinesOf(call.m_FileKey, *call.m_Text);
        auto entry = k_ItemJson(call.m_Name, call.m_Kind, call.m_Detail, call.m_FilePath, call.m_FileKey, symbolLines,
                                call.m_Extent, call.m_Selection);
        std::sort(call.m_FromSites.begin(), call.m_FromSites.end(),
                  [](const auto& a, const auto& b)
                  {
                      return std::tie(std::get<0>(a), std::get<1>(a).m_Start, std::get<1>(a).m_End) <
                             std::tie(std::get<0>(b), std::get<1>(b).m_Start, std::get<1>(b).m_End);
                  });
        auto ranges = Json::Array();
        for (const auto& [k_SiteKey, k_SiteSpan, k_SiteText] : call.m_FromSites)
        {
            ranges.Push(k_LinesOf(k_SiteKey, *k_SiteText).Range(k_SiteSpan, m_Utf8));
        }
        result.Push(
            Json::Object().Set(incoming ? "from" : "to", std::move(entry)).Set("fromRanges", std::move(ranges)));
    }
    return result;
}
} // namespace Agni::Lsp
