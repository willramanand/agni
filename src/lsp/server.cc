// Agni language server: bounded stdio transport, document store with overlays, frontend
// analysis without code generation, and editor requests answered from checker data.
#include "lsp/internal/project_context.h"
#include "lsp/server.h"

#include "source/package_spelling.h"
#include "source/source_limits.h"
#include "support/tool_name.h"

namespace crux::lsp {
// Only ids a request may carry (integer, or a string of at most 256 bytes) are remembered;
// any other id could never match, and long ones would hold up to 4096 x 16 MiB.
void Server::remember_cancellation(const Json& id) {
    if (!(id.Integer() || (id.IsString() && id.Text().size() <= max_cancel_id_bytes))) {
        return;
    }
    auto key = id.Dump();
    if (cancelled.insert(key).second) {
        cancelled_order.push_back(std::move(key));
        if (cancelled_order.size() > max_remembered_cancellations) {
            cancelled.erase(cancelled_order.front());
            cancelled_order.pop_front();
        }
    }
}
// Absorbs arrived frames; cancellations take effect immediately, ahead of queue order.
void Server::pull(bool wait, std::optional<std::chrono::steady_clock::time_point> deadline) {
    std::deque<Frame> frames;
    inbox.take(frames, wait, deadline);
    for (auto& frame : frames) {
        Pending item;
        item.cost = frame_cost(frame);
        item.eof = frame.eof;
        item.fatal = std::move(frame.fatal);
        if (!item.eof && item.fatal.empty()) {
            try {
                item.message = ParseJson(frame.body);
            } catch (const JsonError& error) {
                item.error = error.what();
            }
            if (item.message.IsObject()) {
                const auto* method = item.message.StringAt("method");
                if (method && *method == "$/cancelRequest") {
                    if (const auto* params = item.message.Get("params")) {
                        if (const auto* id = params->Get("id")) {
                            remember_cancellation(*id);
                        }
                    }
                    inbox.release(item.cost);
                    continue;
                }
            }
        }
        pending.push_back(std::move(item));
    }
}
bool Server::take_cancellation(const Json& id) {
    pull(false);
    auto key = id.Dump();
    if (!cancelled.erase(key)) {
        return false;
    }
    std::erase(cancelled_order, key);
    return true;
}
bool Server::change_pending(const std::string& uri) const {
    for (const auto& item : pending) {
        const auto* method = item.message.StringAt("method");
        if (!method || *method != "textDocument/didChange") {
            continue;
        }
        const auto* params = item.message.Get("params");
        const auto* document = params ? params->Get("textDocument") : nullptr;
        const auto* changed = document ? document->StringAt("uri") : nullptr;
        if (changed && *changed == uri) {
            return true;
        }
    }
    return false;
}
Json Server::initialize(const Json& params) {
    bool offers_utf8 = false;
    if (const auto* capabilities = params.Get("capabilities")) {
        if (const auto* general = capabilities->Get("general")) {
            if (const auto* encodings = general->Get("positionEncodings")) {
                for (const auto& encoding : encodings->Items()) {
                    offers_utf8 =
                        offers_utf8 || (encoding.IsString() && encoding.Text() == "utf-8");
                }
            }
        }
    }
    utf8 = offers_utf8;
    snippets = false;
    if (const auto* capabilities = params.Get("capabilities")) {
        const auto* document = capabilities->Get("textDocument");
        const auto* completion = document ? document->Get("completion") : nullptr;
        const auto* item = completion ? completion->Get("completionItem") : nullptr;
        const auto* support = item ? item->Get("snippetSupport") : nullptr;
        snippets = support && support->AsBoolean();
        const auto* client = capabilities->Get("workspace");
        const auto* watched = client ? client->Get("didChangeWatchedFiles") : nullptr;
        const auto* dynamic = watched ? watched->Get("dynamicRegistration") : nullptr;
        watch_files = dynamic && dynamic->AsBoolean();
        const auto* hints = client ? client->Get("inlayHint") : nullptr;
        const auto* refresh = hints ? hints->Get("refreshSupport") : nullptr;
        hint_refresh = refresh && refresh->AsBoolean();
        const auto* workspace_edit = client ? client->Get("workspaceEdit") : nullptr;
        const auto* versioned = workspace_edit ? workspace_edit->Get("documentChanges") : nullptr;
        document_changes = versioned && versioned->AsBoolean();
        const auto* published = document ? document->Get("publishDiagnostics") : nullptr;
        const auto* described = published ? published->Get("codeDescriptionSupport") : nullptr;
        code_descriptions = described && described->AsBoolean();
        const auto* related = published ? published->Get("relatedInformation") : nullptr;
        origin_locations = related && related->AsBoolean();
    }
    apply_hint_settings(params.Get("initializationOptions"));
    if (const auto* name = target_setting(params.Get("initializationOptions"))) {
        if (const auto* selected = name->empty() ? &host_target() : find_target(*name)) {
            target = selected;
        } else {
            show_message(1, "unknown Agni target profile '" + *name + "'; using '" + target->name +
                                "'");
        }
    }
    testing = testing_setting(params.Get("initializationOptions"));
    // D341: initializationOptions `agni.prewarm` overrides the default
    // (off when testing).
    {
        const auto* options = params.Get("initializationOptions");
        const auto* agni = options && options->IsObject() ? options->Get("agni") : nullptr;
        const Json* value = nullptr;
        if (options && options->IsObject()) {
            value = options->Get("agni.prewarm");
        }
        if (!value && agni && agni->IsObject()) {
            value = agni->Get("prewarm");
        }
        prewarm = value && value->IsBoolean() ? value->AsBoolean() : !testing;
        // D343: test-only lower semantic token cap, agni.semanticTokenCap
        // in [1, max_semantic_tokens], read only with testing enabled.
        std::optional<int64_t> cap;
        if (testing) {
            if (options && options->IsObject()) {
                cap = options->IntegerAt("agni.semanticTokenCap");
            }
            if (!cap && agni && agni->IsObject()) {
                cap = agni->IntegerAt("semanticTokenCap");
            }
        }
        semantic_token_cap = cap && *cap >= 1 && static_cast<uint64_t>(*cap) <= max_semantic_tokens
                                 ? static_cast<size_t>(*cap)
                                 : max_semantic_tokens;
    }
    set_folders(params);
    initialized = true;
    auto sync = Json::Object()
                    .Set("openClose", Json::Boolean(true))
                    .Set("change", Json::Number(2))
                    .Set("save", Json::Object().Set("includeText", Json::Boolean(false)));
    auto capabilities =
        Json::Object()
            .Set("positionEncoding", Json::String(utf8 ? "utf-8" : "utf-16"))
            .Set("textDocumentSync", std::move(sync))
            .Set("hoverProvider", Json::Boolean(true))
            .Set("definitionProvider", Json::Boolean(true))
            .Set("typeDefinitionProvider", Json::Boolean(true))
            .Set("completionProvider",
                 Json::Object()
                     .Set("triggerCharacters",
                          Json::Array().Push(Json::String(".")).Push(Json::String(":")))
                     .Set("resolveProvider", Json::Boolean(false)))
            .Set("signatureHelpProvider",
                 Json::Object()
                     .Set("triggerCharacters",
                          Json::Array().Push(Json::String("(")).Push(Json::String(",")))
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
            .Set("semanticTokensProvider",
                 Json::Object()
                     .Set("legend", semantic_tokens_legend())
                     .Set("range", Json::Boolean(true))
                     .Set("full", Json::Object().Set("delta", Json::Boolean(true))))
            .Set("inlayHintProvider", Json::Object().Set("resolveProvider", Json::Boolean(false)))
            .Set("callHierarchyProvider", Json::Boolean(true))
            .Set(
                "codeActionProvider",
                Json::Object().Set("codeActionKinds", Json::Array().Push(Json::String("quickfix"))))
            .Set("workspace",
                 Json::Object().Set("workspaceFolders",
                                    Json::Object()
                                        .Set("supported", Json::Boolean(true))
                                        .Set("changeNotifications", Json::Boolean(true))));
    return Json::Object()
        .Set("capabilities", std::move(capabilities))
        .Set("serverInfo", Json::Object()
                               .Set("name", Json::String("agni-lsp"))
                               .Set("version", Json::String(CRUX_COMPILER_VERSION)));
}
namespace {
// What a request's params must hold before its handler runs (security: every method declares
// its schema here; positions are then read through LineIndex::offset, URIs through uri_path).
enum class ParamShape {
    None,      // anything (unused)
    Document,  // textDocument.uri: string
    Position,  // + position: {line, character}
    Range,     // + range: {start, end} positions
    Positions, // + positions: [position], at most max_selection_positions (D236)
    Query,     // query: string of at most max_workspace_query_bytes (no textDocument)
    Rename,    // Position + newName: string of at most max_rename_name_bytes
    Item,      // item: {uri: string, selectionRange: {start, end}} (no textDocument)
};
bool valid_position(const Json* position) {
    if (!position || !position->IsObject()) {
        return false;
    }
    for (const auto* key : {"line", "character"}) {
        const auto value = position->IntegerAt(key);
        if (!value || *value < 0 || *value > max_position_value) {
            return false;
        }
    }
    return true;
}
std::string params_problem(ParamShape shape, const Json& params) {
    if (shape == ParamShape::None) {
        return {};
    }
    if (shape == ParamShape::Query) {
        const auto* query = params.StringAt("query");
        if (!query || query->size() > max_workspace_query_bytes) {
            return "params.query must be a string of at most " +
                   std::to_string(max_workspace_query_bytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Item) {
        const auto* item = params.Get("item");
        const auto* range = item && item->IsObject() ? item->Get("selectionRange") : nullptr;
        if (!item || !item->IsObject() || !item->StringAt("uri") || !range ||
            !range->IsObject() || !valid_position(range->Get("start")) ||
            !valid_position(range->Get("end"))) {
            return "params.item must hold uri: string and selectionRange: {start, end}";
        }
        return {};
    }
    const auto* document = params.Get("textDocument");
    if (!document || !document->IsObject() || !document->StringAt("uri")) {
        return "params.textDocument.uri must be a string";
    }
    if ((shape == ParamShape::Position || shape == ParamShape::Rename) &&
        !valid_position(params.Get("position"))) {
        return "params.position must be {line, character} with integers 0 .. 2^31 - 1";
    }
    if (shape == ParamShape::Rename) {
        const auto* name = params.StringAt("newName");
        if (!name || name->size() > max_rename_name_bytes) {
            return "params.newName must be a string of at most " +
                   std::to_string(max_rename_name_bytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Positions) {
        const auto* positions = params.Get("positions");
        if (!positions || !positions->IsArray() ||
            positions->Items().size() > max_selection_positions) {
            return "params.positions must be an array of at most " +
                   std::to_string(max_selection_positions) + " positions";
        }
        for (const auto& position : positions->Items()) {
            if (!valid_position(&position)) {
                return "params.positions must hold {line, character} with integers 0 .. 2^31 - 1";
            }
        }
    }
    if (shape == ParamShape::Range) {
        const auto* range = params.Get("range");
        if (!range || !range->IsObject() || !valid_position(range->Get("start")) ||
            !valid_position(range->Get("end"))) {
            return "params.range must be {start, end} positions with integers 0 .. 2^31 - 1";
        }
    }
    return {};
}
// A method name echoed in an error, cut on a UTF-8 boundary.
std::string echoed(const std::string& method) {
    if (method.size() <= max_echoed_method_bytes) {
        return method;
    }
    size_t cut = max_echoed_method_bytes;
    while (cut > 0 && (static_cast<unsigned char>(method[cut]) & 0xc0) == 0x80) {
        --cut;
    }
    return method.substr(0, cut) + "...";
}
// The first `budget` nodes of a DocumentSymbol tree in preorder; children of a kept node that
// do not fit are dropped.
Json first_symbols(const Json& symbols, size_t& budget) {
    auto kept = Json::Array();
    for (const auto& symbol : symbols.Items()) {
        if (budget == 0) {
            break;
        }
        --budget;
        auto copy = Json::Object();
        for (const auto& [key, value] : symbol.Members()) {
            copy.Set(key, key == "children" ? first_symbols(value, budget) : value);
        }
        kept.Push(std::move(copy));
    }
    return kept;
}
size_t count_symbols(const Json& symbols) {
    size_t total = 0;
    for (const auto& symbol : symbols.Items()) {
        total += 1;
        if (const auto* children = symbol.Get("children"); children && children->IsArray()) {
            total += count_symbols(*children);
        }
    }
    return total;
}
} // namespace

// One row per request method after the lifecycle (initialize / shutdown): its params schema,
// its response cap, and whether a refused document (over a bound) still answers.
struct Server::RequestSpec {
    std::string_view method;
    ParamShape params = ParamShape::None;
    size_t max_symbols = 0;       // response cap on a DocumentSymbol tree; 0 = not a list
    bool answers_refused = false; // false: a refused document answers null
    bool testing_only = false;    // D216: unknown (-32601) unless agni.testing was set
    Json (*document_handler)(Server&, Document&, const Json&) = nullptr;
    Json (*handler)(Server&, const Json&) = nullptr; // no document
};
const std::vector<Server::RequestSpec>& Server::request_table() {
    static const std::vector<RequestSpec> table = {
        {.method = "textDocument/hover",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler = [](Server& server, Document& document,
                                const Json& params) { return server.hover(document, params); }},
        {.method = "textDocument/definition",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.definition(document, params);
             }},
        {.method = "textDocument/typeDefinition",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.type_definition(document, params);
             }},
        {.method = "textDocument/completion",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.completion(document, params);
             }},
        {.method = "textDocument/signatureHelp",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.signature_help(document, params);
             }},
        {.method = "textDocument/foldingRange",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.folding_ranges(document); }},
        {.method = "textDocument/selectionRange",
         .params = ParamShape::Positions,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.selection_ranges(document, params);
             }},
        {.method = "textDocument/documentSymbol",
         .params = ParamShape::Document,
         .max_symbols = max_document_symbols,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.document_symbols(document); }},
        {.method = "textDocument/formatting",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.formatting(document); }},
        {.method = "textDocument/rangeFormatting",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.range_formatting(document, params);
             }},
        {.method = "textDocument/references",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.references(document, params);
             }},
        {.method = "textDocument/documentHighlight",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.document_highlight(document, params);
             }},
        {.method = "textDocument/prepareRename",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.prepare_rename(document, params);
             }},
        {.method = "textDocument/rename",
         .params = ParamShape::Rename,
         .document_handler = [](Server& server, Document& document,
                                const Json& params) { return server.rename(document, params); }},
        {.method = "textDocument/semanticTokens/full",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.semantic_tokens_full(document); }},
        {.method = "textDocument/semanticTokens/full/delta",
         .params = ParamShape::Document,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.semantic_tokens_delta(document, params);
             }},
        {.method = "textDocument/semanticTokens/range",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.semantic_tokens_range(document, params);
             }},
        {.method = "textDocument/inlayHint",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.inlay_hints(document, params);
             }},
        {.method = "textDocument/codeAction",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.code_actions(document, params);
             }},
        {.method = "textDocument/prepareCallHierarchy",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.prepare_call_hierarchy(document, params);
             }},
        {.method = "callHierarchy/incomingCalls",
         .params = ParamShape::Item,
         .handler = [](Server& server,
                       const Json& params) { return server.call_hierarchy(params, true); }},
        {.method = "callHierarchy/outgoingCalls",
         .params = ParamShape::Item,
         .handler = [](Server& server,
                       const Json& params) { return server.call_hierarchy(params, false); }},
        {.method = "workspace/symbol",
         .params = ParamShape::Query,
         .handler = [](Server& server,
                       const Json& params) { return server.workspace_symbols(params); }},
        {.method = "agni/stats",
         .testing_only = true,
         .handler = [](Server& server, const Json& params) { return server.stats_result(params); }},
        {.method = "agni/dumpAnalysis",
         .params = ParamShape::Document,
         .testing_only = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.dump_analysis(document, params);
             }},
    };
    return table;
}
Json Server::capped(const RequestSpec& spec, Json result) {
    if (!spec.max_symbols || !result.IsArray()) {
        return result;
    }
    const auto total = count_symbols(result);
    if (total <= spec.max_symbols) {
        return result;
    }
    size_t budget = spec.max_symbols;
    ++stats.truncated_responses;
    show_message(2, std::string(spec.method) + ": " + std::to_string(total) +
                        " results, showing the first " + std::to_string(spec.max_symbols));
    return first_symbols(result, budget);
}
Json Server::stats_result(const Json&) {
    auto requests = Json::Object();
    for (const auto& [method, count] : stats.requests) {
        requests.Set(method, Json::Number(count));
    }
    size_t analyzed = 0;
    for (const auto& [key, document] : documents) {
        analyzed += document.analysis ? 1 : 0;
    }
    auto fallbacks = Json::Object();
    for (const auto& [reason, count] : stats.fallbacks) {
        fallbacks.Set(reason, Json::Number(count));
    }
    int64_t manual_walks = 0;
    {
        const std::lock_guard guard(manual_lock);
        manual_walks = manual_lookups;
    }
    auto probe_fallbacks = Json::Object();
    for (const auto& [reason, count] : stats.probe_fallbacks) {
        probe_fallbacks.Set(reason, Json::Number(count));
    }
    return Json::Object()
        .Set("finished_analyses", Json::Number(stats.finished_analyses))
        .Set("full_analyses", Json::Number(stats.full_analyses))
        .Set("incremental_analyses", Json::Number(stats.incremental_analyses))
        .Set("units_rechecked", Json::Number(stats.units_rechecked))
        .Set("fallbacks", std::move(fallbacks))
        .Set("interned_type_name_bytes", Json::Number(stats.interned_type_name_bytes))
        .Set("analyses_started", Json::Number(stats.analyses_started))
        .Set("cancelled_analyses", Json::Number(stats.cancelled_analyses))
        .Set("superseded_analyses", Json::Number(stats.superseded_analyses))
        .Set("project_resolutions", Json::Number(ProjectResolutions()))
        .Set("manual_lookups", Json::Number(manual_walks))
        .Set("analysis_holds", Json::Number(analysis_holds()))
        .Set("analyzing", Json::Boolean(in_flight.has_value()))
        .Set("position_indexes", Json::Number(stats.position_indexes))
        .Set("hint_references", Json::Number(stats.hint_references))
        .Set("truncated_responses", Json::Number(stats.truncated_responses))
        .Set("probe_analyses", Json::Number(stats.probe_analyses))
        .Set("probe_hits", Json::Number(stats.probe_hits))
        .Set("probe_rechecks", Json::Number(stats.probe_rechecks))
        .Set("probe_body_rechecks", Json::Number(stats.probe_body_rechecks))
        .Set("probe_disk_trusted", Json::Number(stats.probe_disk_trusted))
        .Set("probe_fallbacks", std::move(probe_fallbacks))
        .Set("prewarms", Json::Number(stats.prewarms))
        .Set("prewarms_kept", Json::Number(stats.prewarms_kept))
        .Set("prewarms_cancelled", Json::Number(stats.prewarms_cancelled))
        .Set("workspace_builds", Json::Number(stats.workspace_builds))
        .Set("cancelled_workspace_builds", Json::Number(stats.cancelled_workspace_builds))
        .Set("workspace_holds", Json::Number(stats.workspace_holds))
        .Set("workspace_programs", Json::Number(stats.workspace_programs))
        .Set("workspace_files", Json::Number(stats.workspace_files))
        .Set("workspace_fresh", Json::Boolean(workspace_fresh()))
        .Set("requests", std::move(requests))
        .Set("open_documents", Json::Number(static_cast<int64_t>(documents.size())))
        .Set("analyzed_documents", Json::Number(static_cast<int64_t>(analyzed)))
        .Set("open_bytes", Json::Number(static_cast<int64_t>(open_bytes())));
}
void Server::request(const Json& id, const std::string& method, const Json& params) {
    if (method == "initialize") {
        if (initialized) {
            send(error_response(id, InvalidRequest, "server is already initialized"));
            return;
        }
        send(result_response(id, initialize(params)));
        return;
    }
    if (!initialized) {
        send(error_response(id, ServerNotInitialized, "server is not initialized"));
        return;
    }
    if (shutting_down) {
        send(error_response(id, InvalidRequest, "server is shutting down"));
        return;
    }
    if (method == "shutdown") {
        shutting_down = true;
        send(result_response(id, Json{}));
        return;
    }
    const auto& table = request_table();
    const auto spec = std::find_if(table.begin(), table.end(), [&](const RequestSpec& entry) {
        return entry.method == method && (!entry.testing_only || testing);
    });
    // A cancellation that arrived meanwhile wins over an error reply too; never send both.
    const auto reply_error = [&](int code, const std::string& message) {
        if (take_cancellation(id)) {
            send(error_response(id, RequestCancelled, "request cancelled"));
            return;
        }
        send(error_response(id, code, message));
    };
    if (spec == table.end()) {
        reply_error(MethodNotFound, "unsupported request: " + echoed(method));
        return;
    }
    if (const auto problem = params_problem(spec->params, params); !problem.empty()) {
        reply_error(InvalidParams, problem);
        return;
    }
    Json result;
    failure.reset();
    if (spec->handler) {
        ++stats.requests[method]; // dispatched requests only
        serving = &id;            // workspace/symbol may wait for the index
        try {
            result = spec->handler(*this, params);
        } catch (const Interrupted&) { // NOLINT(bugprone-empty-catch): answered below
        } catch (...) {
            serving = nullptr;
            throw;
        }
        serving = nullptr;
    } else {
        auto* document = find(&params);
        if (!document) {
            reply_error(InvalidParams, "textDocument is not open");
            return;
        }
        ++stats.requests[method];
        // D237: spelled by the document's own plan; current() rebinds after a re-analysis.
        const PackageSpellingScope spelling(document->analysis ? document->analysis->spellings
                                                               : nullptr);
        if (document->refused.empty() || spec->answers_refused) {
            // D212: waits for the worker inside the handler can be cancelled by this id.
            serving = &id;
            try {
                result = capped(*spec, spec->document_handler(*this, *document, params));
            } catch (const Interrupted&) { // NOLINT(bugprone-empty-catch): answered below
            } catch (...) {
                serving = nullptr;
                throw;
            }
            serving = nullptr;
        }
    }
    // A cancellation that arrived during the work still wins; never send both.
    if (take_cancellation(id)) {
        send(error_response(id, RequestCancelled, "request cancelled"));
        return;
    }
    if (failure) {
        auto [code, message] = std::move(*failure);
        failure.reset();
        send(error_response(id, code, message));
        return;
    }
    send(result_response(id, std::move(result)));
}
void Server::notify(const std::string& method, const Json& params) {
    if (method == "exit") {
        exit_code = shutting_down ? 0 : 1;
        return;
    }
    if (!initialized || shutting_down) {
        return;
    }
    if (method == "textDocument/didOpen") {
        did_open(params);
    } else if (method == "textDocument/didChange") {
        did_change(params);
    } else if (method == "textDocument/didClose") {
        did_close(params);
    } else if (method == "textDocument/didSave") {
        // A save is the fallback for clients without file watchers (D239): resolve again.
        ForgetProjectContexts();
        forget_bases(); // D241: the saved file's importers' stamps may predate the write
        mark_all_stale();
    } else if (method == "workspace/didChangeConfiguration") {
        did_change_configuration(params);
    } else if (method == "workspace/didChangeWatchedFiles") {
        did_change_watched_files(params);
    } else if (method == "workspace/didChangeWorkspaceFolders") {
        did_change_workspace_folders(params);
    } else if (method == "initialized") {
        register_watchers();
    }
    // `initialized`, `$/` notifications and unknown notifications need no action.
}
void Server::dispatch(Pending& item) {
    if (item.eof) {
        exit_code = shutting_down ? 0 : 1;
        return;
    }
    if (!item.fatal.empty()) {
        log("protocol error: " + item.fatal + "; exiting");
        exit_code = exit_protocol_error;
        return;
    }
    if (!item.error.empty()) {
        send(error_response(Json{}, ParseError, "invalid JSON: " + item.error));
        return;
    }
    const auto& message = item.message;
    const auto* method = message.IsObject() ? message.Get("method") : nullptr;
    const auto* id = message.IsObject() ? message.Get("id") : nullptr;
    if (id && !id->IsString() && !id->Integer()) {
        send(error_response(Json{}, InvalidRequest, "request id must be an integer or string"));
        return;
    }
    if (!method || !method->IsString()) {
        if (!id || !message.IsObject()) {
            send(error_response(Json{}, InvalidRequest, "message is not a JSON-RPC request"));
        }
        return; // responses to server requests are not expected; ignore them
    }
    static const Json empty = Json::Object();
    const auto* params = message.Get("params");
    const auto& arguments = params && params->IsObject() ? *params : empty;
    if (!id) {
        notify(method->Text(), arguments);
        return;
    }
    if (take_cancellation(*id)) {
        send(error_response(*id, RequestCancelled, "request cancelled"));
        return;
    }
    request(*id, method->Text(), arguments);
}
int Server::run() {
    while (!exit_code) {
        pull(false);
        if (collect()) {
            continue;
        }
        if (pending.empty()) {
            // Background analysis (D212): one job at a time, own edits first, dependents after
            // their debounce; the wait ends at a frame, a finished job or that debounce.
            std::optional<std::chrono::steady_clock::time_point> deadline;
            if (initialized && !shutting_down && !in_flight) {
                const auto now = std::chrono::steady_clock::now();
                if (auto* document = next_stale(now, deadline)) {
                    submit(*document);
                    continue;
                }
                // Then the active document's probe base (D341): its first completion's.
                bool backed_off = false;
                if (submit_prewarm(now, deadline, backed_off)) {
                    continue;
                }
                // Then the workspace index (D246), once documents are analyzed; a backed-off
                // prewarm holds it (D345): the requests that backed it off would cancel it too.
                if (workspace_due(now, deadline)) {
                    if (!backed_off) {
                        submit_workspace(true);
                        continue;
                    }
                    ++stats.workspace_holds;
                }
            }
            pull(true, deadline);
            continue;
        }
        auto item = std::move(pending.front());
        pending.pop_front();
        try {
            dispatch(item);
        } catch (const std::exception& error) {
            log(std::string("internal error: ") + error.what());
            if (transport_hooks.internal_error) {
                transport_hooks.internal_error(error.what());
            }
            const auto* id = item.message.IsObject() ? item.message.Get("id") : nullptr;
            if (id && item.message.Get("method")) {
                send(error_response(*id, -32603, std::string("internal error: ") + error.what()));
            }
        }
        inbox.release(item.cost);
    }
    return *exit_code;
}
int run_language_server(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument != "--stdio") {
            const auto cli = tool_name;
            std::fprintf(stderr, "%.*s lsp: unsupported option '%s'; usage: %.*s lsp [--stdio]\n",
                         static_cast<int>(cli.size()), cli.data(), argv[i],
                         static_cast<int>(cli.size()), cli.data());
            return 1;
        }
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    set_error_limit(max_document_errors);
    Inbox inbox;
    std::thread reader(read_messages, std::ref(inbox));
    reader.detach();
    int code = 1;
    try {
        code = Server(inbox).run();
    } catch (const std::exception& error) {
        log(std::string("fatal error: ") + error.what());
    }
    std::fflush(stdout);
    std::fflush(stderr);
    // The reader may still block on stdin; leave without joining or running destructors.
    std::_Exit(code);
}
} // namespace crux::lsp
