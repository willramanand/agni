#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "diagnostic_render.hpp"
#include "integrations/veyl/Cache.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
namespace Fs = std::filesystem;
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
namespace
{
auto VeylSpan(const Json& site) -> std::optional<Span>
{
    auto first = site.IntegerAt("start");
    auto last = site.IntegerAt("end");
    if (!first || !last || *first < 0 || *last <= *first)
    {
        return {};
    }
    return Span{static_cast<size_t>(*first), static_cast<size_t>(*last)};
}

// Clients can present CRLF files with LF-only line endings. The LSP position
// remains the same, but indexed byte spans must refer to the original buffer.
auto SameLines(std::string_view left, std::string_view right) -> bool
{
    const auto k_Take = [](std::string_view& text)
    {
        if (text.starts_with("\r\n"))
        {
            text.remove_prefix(1);
        }
        const char k_C = text.front();
        text.remove_prefix(1);
        return k_C;
    };
    while (!left.empty() && !right.empty())
    {
        if (k_Take(left) != k_Take(right))
        {
            return false;
        }
    }
    return left.empty() && right.empty();
}

struct IndexedFile
{
    std::string m_Uri, m_Text;
    Json m_Version;
    std::set<std::pair<size_t, size_t>> m_Spans;
};
auto Query(const Fs::path& index, const NavigationQuery& query) -> std::optional<Json>
{
    const auto& params = query.m_Params;
    const auto k_Kind = query.m_Kind;
    const auto k_Utf8 = query.m_Utf8;
    const auto k_DocumentChanges = query.m_DocumentChanges;
    const bool k_Rename = k_Kind == NavigationKind::Rename || k_Kind == NavigationKind::PrepareRename;
    const auto k_Reject = [&](const char* why) -> std::optional<Json>
    {
        if (k_Rename)
        {
            query.m_Refuse(std::string("cannot rename Veyl declaration: ") + why);
            return Json{};
        }
        return std::nullopt;
    };
    const auto k_IndexRead = ReadBounded(index, 16 * size_t{1024} * 1024);
    if (k_IndexRead.m_Status != BoundedRead::Status::Ok)
    {
        return k_Reject("index unavailable, run agni check");
    }
    auto parsed = TryParseJson(k_IndexRead.m_Text);
    if (!parsed.m_Value)
    {
        return k_Reject("index unavailable, run agni check");
    }
    const auto& data = *parsed.m_Value;
    const auto* symbols = data.Get("symbols");
    const auto* hashes = data.Get("sha256");
    if (data.IntegerAt("format") != 1 || !symbols || !symbols->IsArray() || !hashes)
    {
        return std::nullopt;
    }
    const auto k_SavedRead = ReadBounded(query.m_Path, 16 * size_t{1024} * 1024);
    if (k_SavedRead.m_Status != BoundedRead::Status::Ok)
    {
        return k_Reject("index unavailable, run agni check");
    }
    const auto& saved = k_SavedRead.m_Text;
    if (!SameLines(saved, query.m_Text))
    {
        return std::nullopt;
    }
    const LineIndex k_Lines(saved);
    const auto k_Cursor = k_Lines.Offset(params.Get("position"), k_Utf8);
    if (!k_Cursor)
    {
        return std::nullopt;
    }
    const Json* match = nullptr;
    Span hit;
    for (const auto& symbol : symbols->Items())
    {
        const auto k_Test = [&](const Json& site)
        {
            auto span = VeylSpan(site);
            auto file = site.StringAt("file");
            if (file && span && *k_Cursor >= span->m_Start && *k_Cursor <= span->m_End && PathKey(*file) == query.m_Key)
            {
                match = &symbol;
                hit = *span;
            }
        };
        k_Test(symbol);
        if (const auto* uses = symbol.Get("uses"))
        {
            for (const auto& use : uses->Items())
            {
                k_Test(use);
            }
        }
        if (match)
        {
            break;
        }
    }
    if (!match)
    {
        return std::nullopt;
    }
    const auto* name = match->StringAt("name");
    const auto* detail = match->StringAt("detail");
    const auto* qualified = match->StringAt("qualified");
    const auto* uses = match->Get("uses");
    if (!name || !detail || !qualified || !uses || !uses->IsArray())
    {
        return k_Reject("invalid index");
    }
    const auto* next = params.StringAt("newName");
    if (next && *name != *next)
    {
        const auto k_Sibling = qualified->substr(0, qualified->rfind('.') + 1) + *next;
        for (const auto& symbol : symbols->Items())
        {
            if (auto other = symbol.StringAt("qualified"); other && *other == k_Sibling)
            {
                return k_Reject("a sibling already has this name");
            }
        }
    }

    // Index paths are project data. Check containment, workspace editability
    // and the exact bytes of each participant, including any unsaved Agni
    // document.
    const auto k_Cache = index.parent_path().parent_path().parent_path();
    const auto k_Root = k_Cache.parent_path().parent_path();
    std::map<std::string, IndexedFile> files;
    Json definition;
    const auto* context = params.Get("context");
    const bool k_Include =
        context && context->Get("includeDeclaration") && context->Get("includeDeclaration")->AsBoolean();
    const auto k_Collect = [&](const Json& site, bool declaration)
    {
        auto path = site.StringAt("file");
        auto span = VeylSpan(site);
        if (!path || !span || !Fs::path(*path).is_absolute())
        {
            return false;
        }
        std::error_code ec;
        const auto k_File = Fs::canonical(*path, ec);
        if (ec)
        {
            return false;
        }
        const auto k_Relative = k_File.lexically_relative(k_Root);
        if (k_Relative.empty() || *k_Relative.begin() == ".." ||
            (k_File.extension() != ".agni" && k_File.extension() != ".uix"))
        {
            return false;
        }
        if (*k_Relative.begin() == ".agni")
        {
            return !declaration; // never rewrite a generated wrapper
        }
        const auto k_Key = PathKey(k_File);
        if (k_Rename && !query.m_Editable(k_Key))
        {
            return false;
        }
        auto [it, fresh] = files.try_emplace(k_Key);
        auto& entry = it->second;
        if (fresh)
        {
            auto fileRead = ReadBounded(k_File, 16 * size_t{1024} * 1024);
            if (fileRead.m_Status != BoundedRead::Status::Ok)
            {
                return false;
            }
            if (auto open = query.m_Open(k_Key))
            {
                entry.m_Text = std::move(fileRead.m_Text);
                if (!SameLines(entry.m_Text, open->m_Text))
                {
                    return false;
                }
                entry.m_Uri = open->m_Uri;
                entry.m_Version = Json::Number(open->m_Version);
            }
            else
            {
                entry.m_Text = std::move(fileRead.m_Text);
                entry.m_Uri = PathUri(k_File);
            }
            const auto* hash = hashes->StringAt(*path);
            if (!hash || sha256_hex(entry.m_Text) != *hash)
            {
                return false;
            }
        }
        if (span->m_End > entry.m_Text.size() ||
            entry.m_Text.compare(span->m_Start, span->m_End - span->m_Start, *name) != 0)
        {
            return false;
        }
        if (declaration)
        {
            definition = Json::Object()
                             .Set("uri", Json::String(entry.m_Uri))
                             .Set("range", LineIndex(entry.m_Text).Range(*span, k_Utf8));
        }
        if (!declaration || k_Include || k_Rename)
        {
            entry.m_Spans.emplace(span->m_Start, span->m_End);
        }
        return true;
    };
    if (!k_Collect(*match, true))
    {
        return k_Reject("source changed or outside the workspace, run agni check");
    }
    for (const auto& site : uses->Items())
    {
        if (!k_Collect(site, false))
        {
            return k_Reject("reference changed or outside the workspace, run agni check");
        }
    }
    if (k_Kind == NavigationKind::Definition)
    {
        return definition;
    }
    if (k_Kind == NavigationKind::Hover)
    {
        return Json::Object()
            .Set("range", k_Lines.Range(hit, k_Utf8))
            .Set("contents", Json::Object()
                                 .Set("kind", Json::String("plaintext"))
                                 .Set("value", Json::String(*qualified + "\n" + *detail)));
    }
    if (k_Kind == NavigationKind::PrepareRename)
    {
        return Json::Object().Set("range", k_Lines.Range(hit, k_Utf8)).Set("placeholder", Json::String(*name));
    }
    auto results = Json::Array();
    auto byUri = Json::Object();
    for (const auto& [k_Key, k_Entry] : files)
    {
        const LineIndex k_Source(k_Entry.m_Text);
        auto edits = Json::Array();
        for (const auto& [k_Start, k_End] : k_Entry.m_Spans)
        {
            auto range = k_Source.Range({k_Start, k_End}, k_Utf8);
            if (!k_Rename)
            {
                results.Push(Json::Object().Set("uri", Json::String(k_Entry.m_Uri)).Set("range", std::move(range)));
            }
            else if (next)
            {
                edits.Push(Json::Object().Set("range", std::move(range)).Set("newText", Json::String(*next)));
            }
        }
        if (k_Rename && k_DocumentChanges)
        {
            results.Push(
                Json::Object()
                    .Set("textDocument",
                         Json::Object().Set("uri", Json::String(k_Entry.m_Uri)).Set("version", k_Entry.m_Version))
                    .Set("edits", std::move(edits)));
        }
        else if (k_Rename)
        {
            byUri.Set(k_Entry.m_Uri, std::move(edits));
        }
    }
    if (!k_Rename)
    {
        return results;
    }
    return k_DocumentChanges ? Json::Object().Set("documentChanges", std::move(results))
                             : Json::Object().Set("changes", std::move(byUri));
}
} // namespace

auto TryLoadProjectNavigation(Project::Graph& graph, const std::function<void(const Fs::path&)>& watch)
    -> std::expected<std::optional<ProjectNavigation>, Project::Error>
{
    auto index = Project::TryAttachProjectCache(graph, watch);
    if (!index)
    {
        return std::unexpected(index.error());
    }
    if (index->empty())
    {
        return std::optional<ProjectNavigation>{std::nullopt};
    }
    return std::optional<ProjectNavigation>{ProjectNavigation{std::move(*index), Query}};
}
} // namespace Agni::Lsp
