#include "diagnostic_render.hpp"
#include "lsp/server.hpp"
#include "platform/files.h"

namespace crux::lsp {
namespace {
std::optional<Span> veyl_span(const Json& site) {
    auto first = site.integer_at("start");
    auto last = site.integer_at("end");
    if (!first || !last || *first < 0 || *last <= *first) {
        return {};
    }
    return Span{static_cast<size_t>(*first), static_cast<size_t>(*last)};
}

// Clients can present CRLF files with LF-only line endings. The LSP position
// remains the same, but indexed byte spans must refer to the original buffer.
bool same_lines(std::string_view left, std::string_view right) {
    const auto take = [](std::string_view& text) {
        if (text.starts_with("\r\n")) {
            text.remove_prefix(1);
        }
        char c = text.front();
        text.remove_prefix(1);
        return c;
    };
    while (!left.empty() && !right.empty()) {
        if (take(left) != take(right)) {
            return false;
        }
    }
    return left.empty() && right.empty();
}

struct IndexedFile {
    std::string uri, text;
    Json version;
    std::set<std::pair<size_t, size_t>> spans;
};
} // namespace

std::optional<Json> Server::veyl_request(Document& document, const Json& params, VeylRequest kind) {
    auto* analysis = current(document);
    if (!analysis || analysis->veyl_index.empty()) {
        return std::nullopt;
    }
    const bool rename = kind == VeylRequest::Rename || kind == VeylRequest::PrepareRename;
    const auto reject = [&](const char* why) -> std::optional<Json> {
        if (rename) {
            failure.emplace(RequestFailed, std::string("cannot rename Veyl declaration: ") + why);
            return Json{};
        }
        return std::nullopt;
    };
    try {
        const auto& index = analysis->veyl_index;
        auto data = parse_json(ReadWholeFile(index, 16 * size_t{1024} * 1024));
        const auto* symbols = data.get("symbols");
        const auto* hashes = data.get("sha256");
        if (data.integer_at("format") != 1 || !symbols || !symbols->is_array() || !hashes) {
            return std::nullopt;
        }
        auto saved = ReadWholeFile(document.path, 16 * size_t{1024} * 1024);
        if (!same_lines(saved, document.text)) {
            return std::nullopt;
        }
        const LineIndex lines(saved);
        const auto cursor = lines.offset(params.get("position"), utf8);
        if (!cursor) {
            return std::nullopt;
        }
        const Json* match = nullptr;
        Span hit;
        for (const auto& symbol : symbols->items()) {
            const auto test = [&](const Json& site) {
                auto span = veyl_span(site);
                auto file = site.string_at("file");
                if (file && span && *cursor >= span->start && *cursor <= span->end &&
                    path_key(*file) == document.key) {
                    match = &symbol;
                    hit = *span;
                }
            };
            test(symbol);
            if (const auto* uses = symbol.get("uses")) {
                for (const auto& use : uses->items()) {
                    test(use);
                }
            }
            if (match) {
                break;
            }
        }
        if (!match) {
            return std::nullopt;
        }
        const auto* name = match->string_at("name");
        const auto* detail = match->string_at("detail");
        const auto* qualified = match->string_at("qualified");
        const auto* uses = match->get("uses");
        if (!name || !detail || !qualified || !uses || !uses->is_array()) {
            return reject("invalid index");
        }
        const auto* next = params.string_at("newName");
        if (next && *name != *next) {
            const auto sibling = qualified->substr(0, qualified->rfind('.') + 1) + *next;
            for (const auto& symbol : symbols->items()) {
                if (auto other = symbol.string_at("qualified"); other && *other == sibling) {
                    return reject("a sibling already has this name");
                }
            }
        }

        // Index paths are project data. Check containment, workspace editability and the
        // exact bytes of each participant, including any unsaved Agni document.
        const auto cache = index.parent_path().parent_path().parent_path();
        const auto root = cache.parent_path().parent_path();
        std::map<std::string, IndexedFile> files;
        Json definition;
        const auto* context = params.get("context");
        const bool include = context && context->get("includeDeclaration") &&
                             context->get("includeDeclaration")->as_boolean();
        const auto collect = [&](const Json& site, bool declaration) {
            auto path = site.string_at("file");
            auto span = veyl_span(site);
            if (!path || !span || !fs::path(*path).is_absolute()) {
                return false;
            }
            const auto file = fs::canonical(*path);
            const auto relative = file.lexically_relative(root);
            if (relative.empty() || *relative.begin() == ".." ||
                (file.extension() != ".agni" && file.extension() != ".uix")) {
                return false;
            }
            if (*relative.begin() == ".agni") {
                return !declaration; // never rewrite a generated wrapper
            }
            const auto key = path_key(file);
            if (rename && !editable(key)) {
                return false;
            }
            auto [it, fresh] = files.try_emplace(key);
            auto& entry = it->second;
            if (fresh) {
                if (auto open = documents.find(key); open != documents.end()) {
                    entry.text = ReadWholeFile(file, 16 * size_t{1024} * 1024);
                    if (!same_lines(entry.text, open->second.text)) {
                        return false;
                    }
                    entry.uri = open->second.uri;
                    entry.version = Json::number(open->second.version);
                } else {
                    entry.text = ReadWholeFile(file, 16 * size_t{1024} * 1024);
                    entry.uri = path_uri(file);
                }
                const auto* hash = hashes->string_at(*path);
                if (!hash || sha256_hex(entry.text) != *hash) {
                    return false;
                }
            }
            if (span->end > entry.text.size() ||
                entry.text.compare(span->start, span->end - span->start, *name) != 0) {
                return false;
            }
            if (declaration) {
                definition = Json::object()
                                 .set("uri", Json::string(entry.uri))
                                 .set("range", LineIndex(entry.text).range(*span, utf8));
            }
            if (!declaration || include || rename) {
                entry.spans.emplace(span->start, span->end);
            }
            return true;
        };
        if (!collect(*match, true)) {
            return reject("source changed or outside the workspace, run agni check");
        }
        for (const auto& site : uses->items()) {
            if (!collect(site, false)) {
                return reject("reference changed or outside the workspace, run agni check");
            }
        }
        if (kind == VeylRequest::Definition) {
            return definition;
        }
        if (kind == VeylRequest::Hover) {
            return Json::object()
                .set("range", lines.range(hit, utf8))
                .set("contents", Json::object()
                                     .set("kind", Json::string("plaintext"))
                                     .set("value", Json::string(*qualified + "\n" + *detail)));
        }
        if (kind == VeylRequest::PrepareRename) {
            return Json::object()
                .set("range", lines.range(hit, utf8))
                .set("placeholder", Json::string(*name));
        }
        auto results = Json::array();
        auto by_uri = Json::object();
        for (const auto& [key, entry] : files) {
            const LineIndex source(entry.text);
            auto edits = Json::array();
            for (const auto& [start, end] : entry.spans) {
                auto range = source.range({start, end}, utf8);
                if (!rename) {
                    results.push(Json::object()
                                     .set("uri", Json::string(entry.uri))
                                     .set("range", std::move(range)));
                } else if (next) {
                    edits.push(Json::object()
                                   .set("range", std::move(range))
                                   .set("newText", Json::string(*next)));
                }
            }
            if (rename && document_changes) {
                results.push(Json::object()
                                 .set("textDocument", Json::object()
                                                          .set("uri", Json::string(entry.uri))
                                                          .set("version", entry.version))
                                 .set("edits", std::move(edits)));
            } else if (rename) {
                by_uri.set(entry.uri, std::move(edits));
            }
        }
        if (!rename) {
            return results;
        }
        return document_changes ? Json::object().set("documentChanges", std::move(results))
                                : Json::object().set("changes", std::move(by_uri));
    } catch (const std::exception&) {
        return reject("index unavailable, run agni check");
    }
}
} // namespace crux::lsp
