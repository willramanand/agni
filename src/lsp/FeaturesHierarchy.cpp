// Call hierarchy (history.md#editor-tooling-r3 R3c.6, D254):
// textDocument/prepareCallHierarchy, callHierarchy/incomingCalls and
// callHierarchy/outgoingCalls over the workspace index. An item the client
// sends back is re-resolved from its uri + selectionRange against the index
// (its `data` is never read, Security); a call is any reference site to a
// function or method that lies inside another function's declaration. Results
// are capped at max_call_hierarchy_calls.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Workspace.hpp"
#include "protocol/Json.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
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
// The callable whose declaration holds `span` in `file` (the innermost when
// nested).
auto Enclosing(const WorkspaceIndex& index, uint32_t file, Span span) -> std::optional<size_t>
{
    std::optional<size_t> best;
    for (size_t i = 0; i < index.m_Symbols.size(); ++i)
    {
        const auto& symbol = index.m_Symbols[i];
        if (symbol.m_File != file || !Callable(symbol) || !Inside(symbol.m_Extent, span))
        {
            continue;
        }
        if (!best || Inside(index.m_Symbols[*best].m_Extent, symbol.m_Extent))
        {
            best = i;
        }
    }
    return best;
}
} // namespace

auto Server::PrepareCallHierarchy(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const LineIndex k_Here(analysis->m_Source->m_Text);
    const auto k_Offset = k_Here.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    const auto k_Found = ResolveAt(*analysis, *k_Offset);
    if (!k_Found || k_Found->m_Target.empty() || k_Found->m_Declaration.m_End <= k_Found->m_Declaration.m_Start)
    {
        return {};
    }
    const auto k_Index = CurrentWorkspace();
    if (!k_Index)
    {
        return {};
    }
    const auto k_TargetKey = PathKey(Fs::path(k_Found->m_Target));
    for (const auto& symbol : k_Index->m_Symbols)
    {
        const auto& file = k_Index->m_Files[symbol.m_File];
        if (Callable(symbol) && file.m_Key == k_TargetKey && symbol.m_Span.m_Start == k_Found->m_Declaration.m_Start &&
            symbol.m_Span.m_End == k_Found->m_Declaration.m_End)
        {
            const LineIndex k_Lines(*file.m_Text);
            auto uri = PathUri(Fs::path(file.m_Path));
            if (const auto k_Open = m_Documents.find(file.m_Key); k_Open != m_Documents.end())
            {
                uri = k_Open->second.m_Uri;
            }
            return Json::Array().Push(Json::Object()
                                          .Set("name", Json::String(symbol.m_Name))
                                          .Set("kind", Json::Number(symbol.m_Kind))
                                          .Set("detail", Json::String(symbol.m_Container))
                                          .Set("uri", Json::String(std::move(uri)))
                                          .Set("range", k_Lines.Range(symbol.m_Extent, m_Utf8))
                                          .Set("selectionRange", k_Lines.Range(symbol.m_Span, m_Utf8)));
        }
    }
    return {};
}

auto Server::CallHierarchy(const Json& params, bool incoming) -> Json
{
    auto result = Json::Array();
    const auto* item = params.Get("item");
    const auto k_Path = UriPath(*item->StringAt("uri"));
    const auto k_Index = CurrentWorkspace();
    if (!k_Path || !k_Index)
    {
        return result;
    }
    // Re-resolve the item: the callable whose name holds selectionRange.start in
    // that file.
    const auto k_Key = PathKey(*k_Path);
    std::optional<uint32_t> fileId;
    for (uint32_t i = 0; i < k_Index->m_Files.size() && !fileId; ++i)
    {
        if (k_Index->m_Files[i].m_Key == k_Key)
        {
            fileId = i;
        }
    }
    if (!fileId)
    {
        return result;
    }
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
    if (!subject)
    {
        return result;
    }
    const auto& picked = k_Index->m_Symbols[*subject];
    const auto k_IdentityOf = [&](const WorkspaceIndex::Symbol& symbol)
    {
        return DeclarationIdentity(k_Index->m_Files[symbol.m_File].m_Key, symbol.m_Span);
    };
    // other symbol index -> call sites (file, span); sorted for a stable answer.
    std::map<size_t, std::vector<WorkspaceIndex::Site>> calls;
    if (incoming)
    {
        if (const auto* sites = k_Index->Sites(k_IdentityOf(picked)))
        {
            for (const auto& site : *sites)
            {
                if (site.m_Declaration)
                {
                    continue;
                }
                if (const auto k_Caller = Enclosing(*k_Index, site.m_File, site.m_Span))
                {
                    calls[*k_Caller].push_back(site);
                }
            }
        }
    }
    else
    {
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
                if (!site.m_Declaration && site.m_File == picked.m_File && Inside(picked.m_Extent, site.m_Span) &&
                    Enclosing(*k_Index, site.m_File, site.m_Span) == subject)
                {
                    calls[k_Callee->second].push_back(site);
                }
            }
        }
    }
    if (calls.size() > k_MaxCallHierarchyCalls)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, std::string(incoming ? "callHierarchy/incomingCalls" : "callHierarchy/outgoingCalls") + ": " +
                           std::to_string(calls.size()) + " results, showing the first " +
                           std::to_string(k_MaxCallHierarchyCalls));
    }
    std::map<uint32_t, std::unique_ptr<LineIndex>> lines;
    const auto k_LinesOf = [&](uint32_t file) -> const LineIndex&
    {
        auto& slot = lines[file];
        if (!slot)
        {
            slot = std::make_unique<LineIndex>(*k_Index->m_Files[file].m_Text);
        }
        return *slot;
    };
    size_t emitted = 0;
    for (auto& [k_Other, sites] : calls)
    {
        if (emitted++ >= k_MaxCallHierarchyCalls)
        {
            break;
        }
        const auto& symbol = k_Index->m_Symbols[k_Other];
        const auto& file = k_Index->m_Files[symbol.m_File];
        auto uri = PathUri(Fs::path(file.m_Path));
        if (const auto k_Open = m_Documents.find(file.m_Key); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
        }
        const auto& symbolLines = k_LinesOf(symbol.m_File);
        auto entry = Json::Object()
                         .Set("name", Json::String(symbol.m_Name))
                         .Set("kind", Json::Number(symbol.m_Kind))
                         .Set("detail", Json::String(symbol.m_Container))
                         .Set("uri", Json::String(std::move(uri)))
                         .Set("range", symbolLines.Range(symbol.m_Extent, m_Utf8))
                         .Set("selectionRange", symbolLines.Range(symbol.m_Span, m_Utf8));
        std::sort(sites.begin(), sites.end());
        auto ranges = Json::Array();
        for (const auto& site : sites)
        {
            ranges.Push(k_LinesOf(site.m_File).Range(site.m_Span, m_Utf8));
        }
        result.Push(
            Json::Object().Set(incoming ? "from" : "to", std::move(entry)).Set("fromRanges", std::move(ranges)));
    }
    return result;
}
} // namespace Agni::Lsp
