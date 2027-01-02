// Agni language server: bounded stdio transport, document store with overlays,
// frontend analysis without code generation, and editor requests answered from
// checker data.
#include "lsp/Server.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h> // IWYU pragma: keep
#include <stdio.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "config.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/LanguageServer.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Transport.hpp"
#include "model/LanguageMode.hpp"
#include "NativeTools.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceLimits.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
// Only ids a request may carry (integer, or a string of at most 256 bytes) are
// remembered; any other id could never match, and long ones would hold up to
// 4096 x 16 MiB.
void Server::RememberCancellation(const Json& id)
{
    if (!id.Integer() && (!id.IsString() || id.Text().size() > k_MaxCancelIdBytes))
    {
        return;
    }
    auto key = id.Dump();
    if (m_Cancelled.insert(key).second)
    {
        m_CancelledOrder.push_back(std::move(key));
        if (m_CancelledOrder.size() > k_MaxRememberedCancellations)
        {
            m_Cancelled.erase(m_CancelledOrder.front());
            m_CancelledOrder.pop_front();
        }
    }
}
// Absorbs arrived frames; cancellations take effect immediately, ahead of queue
// order.
void Server::Pull(bool wait, std::optional<std::chrono::steady_clock::time_point> deadline)
{
    std::deque<Frame> frames;
    m_Inbox.Take(frames, wait, deadline);
    for (auto& frame : frames)
    {
        Pending item;
        item.m_Cost = FrameCost(frame);
        item.m_Eof = frame.m_Eof;
        item.m_Fatal = std::move(frame.m_Fatal);
        if (!item.m_Eof && item.m_Fatal.empty())
        {
            auto parsed = TryParseJson(frame.m_Body);
            if (!parsed.m_Value)
            {
                item.m_Error = std::move(parsed.m_Error);
            }
            else
            {
                item.m_Message = std::move(*parsed.m_Value);
            }
            if (item.m_Message.IsObject())
            {
                const auto* method = item.m_Message.StringAt("method");
                if (method && *method == "$/cancelRequest")
                {
                    if (const auto* params = item.m_Message.Get("params"))
                    {
                        if (const auto* id = params->Get("id"))
                        {
                            RememberCancellation(*id);
                        }
                    }
                    m_Inbox.Release(item.m_Cost);
                    continue;
                }
            }
        }
        m_Pending.push_back(std::move(item));
    }
}
auto Server::TakeCancellation(const Json& id) -> bool
{
    Pull(false);
    const auto k_Key = id.Dump();
    if (!m_Cancelled.erase(k_Key))
    {
        return false;
    }
    std::erase(m_CancelledOrder, k_Key);
    return true;
}
auto Server::ChangePending(const std::string& uri) const -> bool
{
    for (const auto& item : m_Pending)
    {
        const auto* method = item.m_Message.StringAt("method");
        if (!method || *method != "textDocument/didChange")
        {
            continue;
        }
        const auto* params = item.m_Message.Get("params");
        const auto* document = params ? params->Get("textDocument") : nullptr;
        const auto* changed = document ? document->StringAt("uri") : nullptr;
        if (changed && *changed == uri)
        {
            return true;
        }
    }
    return false;
}
auto Server::Initialize(const Json& params) -> Json
{
    bool offersUtf8 = false;
    if (const auto* capabilities = params.Get("capabilities"))
    {
        if (const auto* general = capabilities->Get("general"))
        {
            if (const auto* encodings = general->Get("positionEncodings"))
            {
                for (const auto& encoding : encodings->Items())
                {
                    offersUtf8 = offersUtf8 || (encoding.IsString() && encoding.Text() == "utf-8");
                }
            }
        }
    }
    m_Utf8 = offersUtf8;
    m_Snippets = false;
    if (const auto* capabilities = params.Get("capabilities"))
    {
        const auto* document = capabilities->Get("textDocument");
        const auto* completion = document ? document->Get("completion") : nullptr;
        const auto* item = completion ? completion->Get("completionItem") : nullptr;
        const auto* support = item ? item->Get("snippetSupport") : nullptr;
        m_Snippets = support && support->AsBoolean();
        const auto* client = capabilities->Get("workspace");
        const auto* watched = client ? client->Get("didChangeWatchedFiles") : nullptr;
        const auto* dynamic = watched ? watched->Get("dynamicRegistration") : nullptr;
        m_WatchFiles = dynamic && dynamic->AsBoolean();
        const auto* hints = client ? client->Get("inlayHint") : nullptr;
        const auto* refresh = hints ? hints->Get("refreshSupport") : nullptr;
        m_HintRefresh = refresh && refresh->AsBoolean();
        const auto* workspaceEdit = client ? client->Get("workspaceEdit") : nullptr;
        const auto* versioned = workspaceEdit ? workspaceEdit->Get("documentChanges") : nullptr;
        m_DocumentChanges = versioned && versioned->AsBoolean();
        const auto* applyEdit = client ? client->Get("applyEdit") : nullptr;
        m_ApplyEdit = applyEdit && applyEdit->AsBoolean();
        const auto* published = document ? document->Get("publishDiagnostics") : nullptr;
        const auto* described = published ? published->Get("codeDescriptionSupport") : nullptr;
        m_CodeDescriptions = described && described->AsBoolean();
        const auto* related = published ? published->Get("relatedInformation") : nullptr;
        m_OriginLocations = related && related->AsBoolean();
    }
    m_Target = &ResolveDefaultTarget(NativeTools::BundledDefaultProfile());
    ApplyHintSettings(params.Get("initializationOptions"));
    if (const auto* name = TargetSetting(params.Get("initializationOptions")))
    {
        if (const auto* selected =
                name->empty() ? &ResolveDefaultTarget(NativeTools::BundledDefaultProfile()) : FindTarget(*name))
        {
            m_Target = selected;
        }
        else
        {
            ShowMessage(1, "unknown Agni target profile '" + *name + "'; using '" + m_Target->m_Name + "'");
        }
    }
    m_Testing = TestingSetting(params.Get("initializationOptions"));
    // D341: initializationOptions `agni.prewarm` overrides the default
    // (off when testing).
    {
        const auto* options = params.Get("initializationOptions");
        const auto* agni = options && options->IsObject() ? options->Get("agni") : nullptr;
        const Json* value = nullptr;
        if (options && options->IsObject())
        {
            value = options->Get("agni.prewarm");
        }
        if (!value && agni && agni->IsObject())
        {
            value = agni->Get("prewarm");
        }
        m_Prewarm = value && value->IsBoolean() ? value->AsBoolean() : !m_Testing;
        // D343: test-only lower semantic token cap, agni.semanticTokenCap
        // in [1, max_semantic_tokens], read only with testing enabled.
        std::optional<int64_t> cap;
        if (m_Testing)
        {
            if (options && options->IsObject())
            {
                cap = options->IntegerAt("agni.semanticTokenCap");
            }
            if (!cap && agni && agni->IsObject())
            {
                cap = agni->IntegerAt("semanticTokenCap");
            }
        }
        m_SemanticTokenCap = cap && *cap >= 1 && static_cast<uint64_t>(*cap) <= k_MaxSemanticTokens
                                 ? static_cast<size_t>(*cap)
                                 : k_MaxSemanticTokens;
    }
    SetFolders(params);
    m_Initialized = true;
    auto sync = Json::Object()
                    .Set("openClose", Json::Boolean(true))
                    .Set("change", Json::Number(2))
                    .Set("save", Json::Object().Set("includeText", Json::Boolean(false)));
    auto capabilities =
        Json::Object()
            .Set("positionEncoding", Json::String(m_Utf8 ? "utf-8" : "utf-16"))
            .Set("textDocumentSync", std::move(sync))
            .Set("hoverProvider", Json::Boolean(true))
            .Set("definitionProvider", Json::Boolean(true))
            .Set("typeDefinitionProvider", Json::Boolean(true))
            .Set("completionProvider",
                 Json::Object()
                     .Set("triggerCharacters", Json::Array().Push(Json::String(".")).Push(Json::String(":")))
                     .Set("resolveProvider", Json::Boolean(false)))
            .Set("signatureHelpProvider",
                 Json::Object()
                     .Set("triggerCharacters", Json::Array().Push(Json::String("(")).Push(Json::String(",")))
                     .Set("retriggerCharacters", Json::Array().Push(Json::String(","))))
            .Set("foldingRangeProvider", Json::Boolean(true))
            .Set("selectionRangeProvider", Json::Boolean(true))
            .Set("documentSymbolProvider", Json::Boolean(true))
            .Set("documentFormattingProvider", Json::Boolean(true))
            .Set("documentRangeFormattingProvider", Json::Boolean(true))
            .Set("referencesProvider", Json::Boolean(true))
            .Set("documentHighlightProvider", Json::Boolean(true))
            .Set("workspaceSymbolProvider", Json::Boolean(true))
            .Set("renameProvider", Json::Object().Set("prepareProvider", Json::Boolean(true)))
            .Set("semanticTokensProvider", Json::Object()
                                               .Set("legend", SemanticTokensLegend())
                                               .Set("range", Json::Boolean(true))
                                               .Set("full", Json::Object().Set("delta", Json::Boolean(true))))
            .Set("inlayHintProvider", Json::Object().Set("resolveProvider", Json::Boolean(false)))
            .Set("callHierarchyProvider", Json::Boolean(true))
            .Set("typeHierarchyProvider", Json::Boolean(true))
            .Set("codeLensProvider", Json::Object().Set("resolveProvider", Json::Boolean(false)))
            .Set("codeActionProvider",
                 Json::Object().Set("codeActionKinds", Json::Array()
                                                           .Push(Json::String("quickfix"))
                                                           .Push(Json::String("refactor"))
                                                           .Push(Json::String("refactor.extract"))
                                                           .Push(Json::String("refactor.inline"))
                                                           .Push(Json::String("refactor.rewrite"))))
            .Set("executeCommandProvider",
                 Json::Object().Set("commands", Json::Array()
                                                    .Push(Json::String("agni.extractFunction"))
                                                    .Push(Json::String("agni.inlineVariable"))
                                                    .Push(Json::String("agni.changeSignature"))
                                                    .Push(Json::String("agni.safeStructReorder"))))
            .Set("workspace",
                 Json::Object().Set("workspaceFolders", Json::Object()
                                                            .Set("supported", Json::Boolean(true))
                                                            .Set("changeNotifications", Json::Boolean(true))));
    return Json::Object()
        .Set("capabilities", std::move(capabilities))
        .Set("serverInfo",
             Json::Object().Set("name", Json::String("agni-lsp")).Set("version", Json::String(AGNI_COMPILER_VERSION)));
}
namespace
{
// What a request's params must hold before its handler runs (security: every
// method declares its schema here; positions are then read through
// LineIndex::offset, URIs through uri_path).
enum class ParamShape
{
    None,      // anything (unused)
    Document,  // textDocument.uri: string
    Position,  // + position: {line, character}
    Range,     // + range: {start, end} positions
    Positions, // + positions: [position], at most max_selection_positions
               // (D236)
    Query,     // query: string of at most max_workspace_query_bytes (no
               // textDocument)
    Rename,    // Position + newName: string of at most max_rename_name_bytes
    Item,      // item: {uri: string, selectionRange: {start, end}} (no textDocument)
    Command,   // command: string, optional arguments: array (no textDocument)
};
auto ValidPosition(const Json* position) -> bool
{
    if (!position || !position->IsObject())
    {
        return false;
    }
    for (const auto* key : {"line", "character"})
    {
        const auto k_Value = position->IntegerAt(key);
        if (!k_Value || *k_Value < 0 || *k_Value > k_MaxPositionValue)
        {
            return false;
        }
    }
    return true;
}
auto ParamsProblem(ParamShape shape, const Json& params) -> std::string
{
    if (shape == ParamShape::None)
    {
        return {};
    }
    if (shape == ParamShape::Query)
    {
        const auto* query = params.StringAt("query");
        if (!query || query->size() > k_MaxWorkspaceQueryBytes)
        {
            return "params.query must be a string of at most " + std::to_string(k_MaxWorkspaceQueryBytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Item)
    {
        const auto* item = params.Get("item");
        const auto* range = item && item->IsObject() ? item->Get("selectionRange") : nullptr;
        if (!item || !item->IsObject() || !item->StringAt("uri") || !range || !range->IsObject() ||
            !ValidPosition(range->Get("start")) || !ValidPosition(range->Get("end")))
        {
            return "params.item must hold uri: string and selectionRange: {start, "
                   "end}";
        }
        return {};
    }
    if (shape == ParamShape::Command)
    {
        const auto* command = params.StringAt("command");
        if (!command || command->empty() || command->size() > k_MaxEchoedMethodBytes)
        {
            return "params.command must be a non-empty string";
        }
        if (const auto* args = params.Get("arguments"); args && !args->IsArray())
        {
            return "params.arguments must be an array";
        }
        return {};
    }
    const auto* document = params.Get("textDocument");
    if (!document || !document->IsObject() || !document->StringAt("uri"))
    {
        return "params.textDocument.uri must be a string";
    }
    if ((shape == ParamShape::Position || shape == ParamShape::Rename) && !ValidPosition(params.Get("position")))
    {
        return "params.position must be {line, character} with integers 0 .. 2^31 "
               "- 1";
    }
    if (shape == ParamShape::Rename)
    {
        const auto* name = params.StringAt("newName");
        if (!name || name->size() > k_MaxRenameNameBytes)
        {
            return "params.newName must be a string of at most " + std::to_string(k_MaxRenameNameBytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Positions)
    {
        const auto* positions = params.Get("positions");
        if (!positions || !positions->IsArray() || positions->Items().size() > k_MaxSelectionPositions)
        {
            return "params.positions must be an array of at most " + std::to_string(k_MaxSelectionPositions) +
                   " positions";
        }
        for (const auto& position : positions->Items())
        {
            if (!ValidPosition(&position))
            {
                return "params.positions must hold {line, character} with integers 0 "
                       ".. 2^31 - 1";
            }
        }
    }
    if (shape == ParamShape::Range)
    {
        const auto* range = params.Get("range");
        if (!range || !range->IsObject() || !ValidPosition(range->Get("start")) || !ValidPosition(range->Get("end")))
        {
            return "params.range must be {start, end} positions with integers 0 .. "
                   "2^31 - 1";
        }
    }
    return {};
}
// A method name echoed in an error, cut on a UTF-8 boundary.
auto Echoed(const std::string& method) -> std::string
{
    if (method.size() <= k_MaxEchoedMethodBytes)
    {
        return method;
    }
    size_t cut = k_MaxEchoedMethodBytes;
    while (cut > 0 && (static_cast<unsigned char>(method[cut]) & 0xc0u) == 0x80u)
    {
        --cut;
    }
    return method.substr(0, cut) + "...";
}
// The first `budget` nodes of a DocumentSymbol tree in preorder; children of a
// kept node that do not fit are dropped.
auto FirstSymbols(const Json& symbols, size_t& budget) -> Json
{
    auto kept = Json::Array();
    for (const auto& symbol : symbols.Items())
    {
        if (budget == 0)
        {
            break;
        }
        --budget;
        auto copy = Json::Object();
        for (const auto& [k_Key, k_Value] : symbol.Members())
        {
            copy.Set(k_Key, k_Key == "children" ? FirstSymbols(k_Value, budget) : k_Value);
        }
        kept.Push(std::move(copy));
    }
    return kept;
}
auto CountSymbols(const Json& symbols) -> size_t
{
    size_t total = 0;
    for (const auto& symbol : symbols.Items())
    {
        total += 1;
        if (const auto* children = symbol.Get("children"); children && children->IsArray())
        {
            total += CountSymbols(*children);
        }
    }
    return total;
}
} // namespace

// One row per request method after the lifecycle (initialize / shutdown): its
// params schema, its response cap, and whether a refused document (over a
// bound) still answers.
struct Server::RequestSpec
{
    std::string_view m_Method;
    ParamShape m_Params = ParamShape::None;
    size_t m_MaxSymbols = 0;       // response cap on a DocumentSymbol tree; 0 = not a list
    bool m_AnswersRefused = false; // false: a refused document answers null
    bool m_TestingOnly = false;    // D216: unknown (-32601) unless agni.testing was set
    Json (*m_DocumentHandler)(Server&, Document&, const Json&) = nullptr;
    Json (*m_Handler)(Server&, const Json&) = nullptr; // no document
};
auto Server::RequestTable() -> const std::vector<Server::RequestSpec>&
{
    static const std::vector<RequestSpec> k_Table = {
        {.m_Method = "textDocument/hover",
         .m_Params = ParamShape::Position,
         .m_AnswersRefused = true,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.Hover(document, params);
         }},
        {.m_Method = "textDocument/definition",
         .m_Params = ParamShape::Position,
         .m_AnswersRefused = true,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.Definition(document, params);
         }},
        {.m_Method = "textDocument/typeDefinition",
         .m_Params = ParamShape::Position,
         .m_AnswersRefused = true,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.TypeDefinition(document, params);
         }},
        {.m_Method = "textDocument/completion",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.Completion(document, params);
         }},
        {.m_Method = "textDocument/signatureHelp",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.SignatureHelp(document, params);
         }},
        {.m_Method = "textDocument/foldingRange",
         .m_Params = ParamShape::Document,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json&)
         {
             return server.FoldingRanges(document);
         }},
        {.m_Method = "textDocument/selectionRange",
         .m_Params = ParamShape::Positions,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.SelectionRanges(document, params);
         }},
        {.m_Method = "textDocument/documentSymbol",
         .m_Params = ParamShape::Document,
         .m_MaxSymbols = k_MaxDocumentSymbols,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json&)
         {
             return server.DocumentSymbols(document);
         }},
        {.m_Method = "textDocument/formatting",
         .m_Params = ParamShape::Document,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json&)
         {
             return server.Formatting(document);
         }},
        {.m_Method = "textDocument/rangeFormatting",
         .m_Params = ParamShape::Range,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.RangeFormatting(document, params);
         }},
        {.m_Method = "textDocument/references",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.References(document, params);
         }},
        {.m_Method = "textDocument/documentHighlight",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.DocumentHighlight(document, params);
         }},
        {.m_Method = "textDocument/prepareRename",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.PrepareRename(document, params);
         }},
        {.m_Method = "textDocument/rename",
         .m_Params = ParamShape::Rename,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.Rename(document, params);
         }},
        {.m_Method = "textDocument/semanticTokens/full",
         .m_Params = ParamShape::Document,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json&)
         {
             return server.SemanticTokensFull(document);
         }},
        {.m_Method = "textDocument/semanticTokens/full/delta",
         .m_Params = ParamShape::Document,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.SemanticTokensDelta(document, params);
         }},
        {.m_Method = "textDocument/semanticTokens/range",
         .m_Params = ParamShape::Range,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.SemanticTokensRange(document, params);
         }},
        {.m_Method = "textDocument/inlayHint",
         .m_Params = ParamShape::Range,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.InlayHints(document, params);
         }},
        {.m_Method = "textDocument/codeAction",
         .m_Params = ParamShape::Range,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.CodeActions(document, params);
         }},
        {.m_Method = "textDocument/prepareCallHierarchy",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.PrepareCallHierarchy(document, params);
         }},
        {.m_Method = "callHierarchy/incomingCalls",
         .m_Params = ParamShape::Item,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.CallHierarchy(params, true);
         }},
        {.m_Method = "callHierarchy/outgoingCalls",
         .m_Params = ParamShape::Item,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.CallHierarchy(params, false);
         }},
        {.m_Method = "textDocument/prepareTypeHierarchy",
         .m_Params = ParamShape::Position,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.PrepareTypeHierarchy(document, params);
         }},
        {.m_Method = "typeHierarchy/supertypes",
         .m_Params = ParamShape::Item,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.TypeHierarchy(params, true);
         }},
        {.m_Method = "typeHierarchy/subtypes",
         .m_Params = ParamShape::Item,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.TypeHierarchy(params, false);
         }},
        {.m_Method = "textDocument/codeLens",
         .m_Params = ParamShape::Document,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json&)
         {
             return server.CodeLens(document);
         }},
        {.m_Method = "workspace/executeCommand",
         .m_Params = ParamShape::Command,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.ExecuteCommand(params);
         }},
        {.m_Method = "workspace/symbol",
         .m_Params = ParamShape::Query,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.WorkspaceSymbols(params);
         }},
        {.m_Method = "agni/stats",
         .m_TestingOnly = true,
         .m_Handler =
             [](Server& server, const Json& params)
         {
             return server.StatsResult(params);
         }},
        {.m_Method = "agni/dumpAnalysis",
         .m_Params = ParamShape::Document,
         .m_TestingOnly = true,
         .m_DocumentHandler =
             [](Server& server, Document& document, const Json& params)
         {
             return server.DumpAnalysis(document, params);
         }},
    };
    return k_Table;
}
auto Server::Capped(const RequestSpec& spec, Json result) -> Json
{
    if (!spec.m_MaxSymbols || !result.IsArray())
    {
        return result;
    }
    const auto k_Total = CountSymbols(result);
    if (k_Total <= spec.m_MaxSymbols)
    {
        return result;
    }
    size_t budget = spec.m_MaxSymbols;
    ++m_Stats.m_TruncatedResponses;
    ShowMessage(2, std::string(spec.m_Method) + ": " + std::to_string(k_Total) + " results, showing the first " +
                       std::to_string(spec.m_MaxSymbols));
    return FirstSymbols(result, budget);
}
auto Server::StatsResult(const Json&) -> Json
{
    auto requests = Json::Object();
    for (const auto& [k_Method, k_Count] : m_Stats.m_Requests)
    {
        requests.Set(k_Method, Json::Number(k_Count));
    }
    size_t analyzed = 0;
    for (const auto& [k_Key, k_Document] : m_Documents)
    {
        analyzed += k_Document.m_Analysis ? 1 : 0;
    }
    auto fallbacks = Json::Object();
    for (const auto& [k_Reason, k_Count] : m_Stats.m_Fallbacks)
    {
        fallbacks.Set(k_Reason, Json::Number(k_Count));
    }
    int64_t manualWalks = 0;
    {
        const std::lock_guard k_Guard(m_ManualLock);
        manualWalks = m_ManualLookups;
    }
    auto probeFallbacks = Json::Object();
    for (const auto& [k_Reason, k_Count] : m_Stats.m_ProbeFallbacks)
    {
        probeFallbacks.Set(k_Reason, Json::Number(k_Count));
    }
    return Json::Object()
        .Set("finished_analyses", Json::Number(m_Stats.m_FinishedAnalyses))
        .Set("full_analyses", Json::Number(m_Stats.m_FullAnalyses))
        .Set("incremental_analyses", Json::Number(m_Stats.m_IncrementalAnalyses))
        .Set("units_rechecked", Json::Number(m_Stats.m_UnitsRechecked))
        .Set("fallbacks", std::move(fallbacks))
        .Set("interned_type_name_bytes", Json::Number(m_Stats.m_InternedTypeNameBytes))
        .Set("analyses_started", Json::Number(m_Stats.m_AnalysesStarted))
        .Set("cancelled_analyses", Json::Number(m_Stats.m_CancelledAnalyses))
        .Set("superseded_analyses", Json::Number(m_Stats.m_SupersededAnalyses))
        .Set("project_resolutions", Json::Number(ProjectResolutions()))
        .Set("manual_lookups", Json::Number(manualWalks))
        .Set("analysis_holds", Json::Number(AnalysisHolds()))
        .Set("analyzing", Json::Boolean(m_InFlight.has_value()))
        .Set("position_indexes", Json::Number(m_Stats.m_PositionIndexes))
        .Set("hint_references", Json::Number(m_Stats.m_HintReferences))
        .Set("truncated_responses", Json::Number(m_Stats.m_TruncatedResponses))
        .Set("probe_analyses", Json::Number(m_Stats.m_ProbeAnalyses))
        .Set("probe_hits", Json::Number(m_Stats.m_ProbeHits))
        .Set("probe_rechecks", Json::Number(m_Stats.m_ProbeRechecks))
        .Set("probe_body_rechecks", Json::Number(m_Stats.m_ProbeBodyRechecks))
        .Set("probe_disk_trusted", Json::Number(m_Stats.m_ProbeDiskTrusted))
        .Set("probe_fallbacks", std::move(probeFallbacks))
        .Set("prewarms", Json::Number(m_Stats.m_Prewarms))
        .Set("prewarms_kept", Json::Number(m_Stats.m_PrewarmsKept))
        .Set("prewarms_cancelled", Json::Number(m_Stats.m_PrewarmsCancelled))
        .Set("workspace_builds", Json::Number(m_Stats.m_WorkspaceBuilds))
        .Set("cancelled_workspace_builds", Json::Number(m_Stats.m_CancelledWorkspaceBuilds))
        .Set("workspace_holds", Json::Number(m_Stats.m_WorkspaceHolds))
        .Set("workspace_rebuilt", Json::Number(m_Stats.m_WorkspaceRebuilt))
        .Set("workspace_discovery_workers", Json::Number(m_Stats.m_WorkspaceDiscoveryWorkers))
        .Set("dependencies_reused", Json::Number(m_Stats.m_DependenciesReused))
        .Set("dependencies_stored", Json::Number(m_Stats.m_DependenciesStored))
        .Set("workspace_root_workers", Json::Number(m_Stats.m_WorkspaceRootWorkers))
        .Set("workspace_dependencies_reused", Json::Number(m_Stats.m_WorkspaceDependenciesReused))
        .Set("workspace_memory_hits", Json::Number(m_Stats.m_WorkspaceMemoryHits))
        .Set("workspace_disk_hits", Json::Number(m_Stats.m_WorkspaceDiskHits))
        .Set("workspace_patched", Json::Number(m_Stats.m_WorkspacePatched))
        .Set("workspace_writes", Json::Number(m_Stats.m_WorkspaceWrites))
        .Set("workspace_programs", Json::Number(m_Stats.m_WorkspacePrograms))
        .Set("workspace_files", Json::Number(m_Stats.m_WorkspaceFiles))
        .Set("qualified_rename", Json::Boolean(m_Workspace && !m_Workspace->m_CallIdentity.empty() &&
                                               WorkspaceFresh(m_Workspace->m_Rename)))
        .Set("catalog_fresh", Json::Boolean(CatalogFresh()))
        .Set("workspace_fresh", Json::Boolean(WorkspaceFresh()))
        .Set("requests", std::move(requests))
        .Set("open_documents", Json::Number(static_cast<int64_t>(m_Documents.size())))
        .Set("analyzed_documents", Json::Number(static_cast<int64_t>(analyzed)))
        .Set("open_bytes", Json::Number(static_cast<int64_t>(OpenBytes())));
}
void Server::Request(const Json& id, const std::string& method, const Json& params)
{
    if (method == "initialize")
    {
        if (m_Initialized)
        {
            Send(ErrorResponse(id, static_cast<int>(ProtocolError::InvalidRequest), "server is already initialized"));
            return;
        }
        Send(ResultResponse(id, Initialize(params)));
        return;
    }
    if (!m_Initialized)
    {
        Send(ErrorResponse(id, static_cast<int>(ProtocolError::ServerNotInitialized), "server is not initialized"));
        return;
    }
    if (m_ShuttingDown)
    {
        Send(ErrorResponse(id, static_cast<int>(ProtocolError::InvalidRequest), "server is shutting down"));
        return;
    }
    if (method == "shutdown")
    {
        m_ShuttingDown = true;
        Send(ResultResponse(id, Json{}));
        return;
    }
    const auto& table = RequestTable();
    const auto k_Spec = std::find_if(table.begin(), table.end(),
                                     [&](const RequestSpec& entry)
                                     {
                                         return entry.m_Method == method && (!entry.m_TestingOnly || m_Testing);
                                     });
    // A cancellation that arrived meanwhile wins over an error reply too; never
    // send both.
    const auto k_ReplyError = [&](int code, const std::string& message)
    {
        if (TakeCancellation(id))
        {
            Send(ErrorResponse(id, static_cast<int>(ProtocolError::RequestCancelled), "request cancelled"));
            return;
        }
        Send(ErrorResponse(id, code, message));
    };
    if (k_Spec == table.end())
    {
        k_ReplyError(static_cast<int>(ProtocolError::MethodNotFound), "unsupported request: " + Echoed(method));
        return;
    }
    if (const auto k_Problem = ParamsProblem(k_Spec->m_Params, params); !k_Problem.empty())
    {
        k_ReplyError(static_cast<int>(ProtocolError::InvalidParams), k_Problem);
        return;
    }
    struct ServingScope
    {
        const Json*& m_Slot;
        ServingScope(const Json*& target, const Json& value) : m_Slot(target)
        {
            m_Slot = &value;
        }
        ~ServingScope()
        {
            m_Slot = nullptr;
        }
    };
    Json result;
    m_Failure.reset();
    m_Interrupted = false;
    if (k_Spec->m_Handler)
    {
        ++m_Stats.m_Requests[method];                // dispatched requests only
        const ServingScope k_Serving(m_Serving, id); // workspace/symbol may wait for the index
        result = k_Spec->m_Handler(*this, params);
    }
    else
    {
        auto* document = Find(&params);
        if (!document)
        {
            k_ReplyError(static_cast<int>(ProtocolError::InvalidParams), "textDocument is not open");
            return;
        }
        ++m_Stats.m_Requests[method];
        // D237: spelled by the document's own plan; current() rebinds after a
        // re-analysis.
        const PackageSpellingScope k_Spelling(document->m_Analysis ? document->m_Analysis->m_Spellings : nullptr);
        if (document->m_Refused.empty() || k_Spec->m_AnswersRefused)
        {
            // D212: waits for the worker inside the handler can be cancelled by this
            // id.
            const ServingScope k_Serving(m_Serving, id);
            auto handlerResult = k_Spec->m_DocumentHandler(*this, *document, params);
            if (!m_Interrupted)
            {
                result = Capped(*k_Spec, std::move(handlerResult));
            }
        }
    }
    m_Interrupted = false;
    // A cancellation that arrived during the work still wins; never send both.
    if (TakeCancellation(id))
    {
        Send(ErrorResponse(id, static_cast<int>(ProtocolError::RequestCancelled), "request cancelled"));
        return;
    }
    if (m_Failure)
    {
        auto [code, message] = std::move(*m_Failure);
        m_Failure.reset();
        Send(ErrorResponse(id, code, message));
        return;
    }
    Send(ResultResponse(id, std::move(result)));
}
void Server::Notify(const std::string& method, const Json& params)
{
    if (method == "exit")
    {
        m_ExitCode = m_ShuttingDown ? 0 : 1;
        return;
    }
    if (!m_Initialized || m_ShuttingDown)
    {
        return;
    }
    if (method == "textDocument/didOpen")
    {
        DidOpen(params);
    }
    else if (method == "textDocument/didChange")
    {
        DidChange(params);
    }
    else if (method == "textDocument/didClose")
    {
        DidClose(params);
    }
    else if (method == "textDocument/didSave")
    {
        // A save is the fallback for clients without file watchers (D239): resolve
        // again.
        ForgetProjectContexts();
        ForgetBases(); // D241: the saved file's importers' stamps may predate the
                       // write
        MarkAllStale();
    }
    else if (method == "workspace/didChangeConfiguration")
    {
        DidChangeConfiguration(params);
    }
    else if (method == "workspace/didChangeWatchedFiles")
    {
        DidChangeWatchedFiles(params);
    }
    else if (method == "workspace/didChangeWorkspaceFolders")
    {
        DidChangeWorkspaceFolders(params);
    }
    else if (method == "initialized")
    {
        RegisterWatchers();
    }
    // `initialized`, `$/` notifications and unknown notifications need no action.
}
void Server::Dispatch(Pending& item)
{
    if (item.m_Eof)
    {
        m_ExitCode = m_ShuttingDown ? 0 : 1;
        return;
    }
    if (!item.m_Fatal.empty())
    {
        Log("protocol error: " + item.m_Fatal + "; exiting");
        m_ExitCode = k_ExitProtocolError;
        return;
    }
    if (!item.m_Error.empty())
    {
        Send(ErrorResponse(Json{}, static_cast<int>(ProtocolError::ParseError), "invalid JSON: " + item.m_Error));
        return;
    }
    const auto& message = item.m_Message;
    const auto* method = message.IsObject() ? message.Get("method") : nullptr;
    const auto* id = message.IsObject() ? message.Get("id") : nullptr;
    if (id && !id->IsString() && !id->Integer())
    {
        Send(ErrorResponse(Json{}, static_cast<int>(ProtocolError::InvalidRequest),
                           "request id must be an integer or string"));
        return;
    }
    if (!method || !method->IsString())
    {
        if (!id || !message.IsObject())
        {
            Send(ErrorResponse(Json{}, static_cast<int>(ProtocolError::InvalidRequest),
                               "message is not a JSON-RPC request"));
        }
        return; // responses to server requests are not expected; ignore them
    }
    static const Json k_Empty = Json::Object();
    const auto* params = message.Get("params");
    const auto& arguments = params && params->IsObject() ? *params : k_Empty;
    if (!id)
    {
        Notify(method->Text(), arguments);
        return;
    }
    if (TakeCancellation(*id))
    {
        Send(ErrorResponse(*id, static_cast<int>(ProtocolError::RequestCancelled), "request cancelled"));
        return;
    }
    Request(*id, method->Text(), arguments);
}
auto Server::Run() -> int
{
    while (!m_ExitCode)
    {
        Pull(false);
        if (Collect())
        {
            continue;
        }
        if (m_Pending.empty())
        {
            // Background analysis (D212): one job at a time, own edits first,
            // dependents after their debounce; the wait ends at a frame, a finished
            // job or that debounce.
            std::optional<std::chrono::steady_clock::time_point> deadline;
            if (m_Initialized && !m_ShuttingDown && !m_InFlight)
            {
                const auto k_Now = std::chrono::steady_clock::now();
                if (auto* document = NextStale(k_Now, deadline))
                {
                    Submit(*document);
                    continue;
                }
                // Then the active document's probe base (D341): its first completion's.
                bool backedOff = false;
                if (SubmitPrewarm(k_Now, deadline, backedOff))
                {
                    continue;
                }
                // Then the workspace index (D246), once documents are analyzed; a
                // backed-off prewarm holds it (D345): the requests that backed it off
                // would cancel it too.
                if (WorkspaceDue(k_Now, deadline))
                {
                    if (!backedOff)
                    {
                        SubmitWorkspace(true);
                        continue;
                    }
                    ++m_Stats.m_WorkspaceHolds;
                }
            }
            Pull(true, deadline);
            continue;
        }
        auto item = std::move(m_Pending.front());
        m_Pending.pop_front();
        Dispatch(item);
        m_Inbox.Release(item.m_Cost);
    }
    return *m_ExitCode;
}
auto RunLanguageServer(int argc, const char* const* argv) -> int
{
    std::optional<LanguageMode> languageModeOverride;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Argument = argv[i];
        if (k_Argument == "--stdio")
        {
            continue;
        }
        if (k_Argument.starts_with("--language="))
        {
            const auto k_Mode = ParseLanguageMode(k_Argument.substr(11));
            if (!k_Mode)
            {
                const auto k_Cli = k_ToolName;
                std::fprintf(stderr, "%.*s lsp: invalid language mode '%s'; expected 'legacy' or '2026'\n",
                             static_cast<int>(k_Cli.size()), k_Cli.data(), argv[i] + 11);
                return 1;
            }
            languageModeOverride = k_Mode;
            continue;
        }
        if (k_Argument == "--language" && i + 1 < argc)
        {
            const auto k_Mode = ParseLanguageMode(argv[++i]);
            if (!k_Mode)
            {
                const auto k_Cli = k_ToolName;
                std::fprintf(stderr, "%.*s lsp: invalid language mode '%s'; expected 'legacy' or '2026'\n",
                             static_cast<int>(k_Cli.size()), k_Cli.data(), argv[i]);
                return 1;
            }
            languageModeOverride = k_Mode;
            continue;
        }
        const auto k_Cli = k_ToolName;
        std::fprintf(
            stderr, "%.*s lsp: unsupported option '%s'; usage: %.*s lsp [--stdio] [--language=<legacy|2026>]\n",
            static_cast<int>(k_Cli.size()), k_Cli.data(), argv[i], static_cast<int>(k_Cli.size()), k_Cli.data());
        return 1;
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    SetErrorLimit(k_MaxDocumentErrors);
    Inbox inbox;
    std::thread reader(ReadMessages, std::ref(inbox));
    reader.detach();
    const int k_Code = Server(inbox, languageModeOverride).Run();
    std::fflush(stdout);
    std::fflush(stderr);
    // The reader may still block on stdin; leave without joining or running
    // destructors.
    std::_Exit(k_Code);
}
} // namespace Agni::Lsp
