// textDocument/formatting and textDocument/rangeFormatting.
#include "diagnostics/stop.h"
#include "lsp/server.h"

namespace crux::lsp {
// Shared formatter; unsafe or unsupported input yields no edits and a message.
std::optional<std::string> Server::formatted(const Document& document) {
    try {
        auto configuration = format_configuration(document.path);
        Source source{display_path(document.path), document.text, {}};
        return format_source(source, configuration.options);
    } catch (const FormatError& error) {
        show_message(2, "Agni formatting refused (" + error.code + "): " + error.what());
    } catch (const Stop&) {
        show_message(2, "Agni formatting refused: the document has syntax the formatter "
                        "cannot safely preserve; no edits were made");
    } catch (const std::exception& error) {
        show_message(2, std::string("Agni formatting refused: ") + error.what());
    }
    return {};
}
Json Server::formatting(const Document& document) {
    auto result = formatted(document);
    if (!result || *result == document.text) {
        return Json::Array();
    }
    const LineIndex lines(document.text);
    return Json::Array().Push(Json::Object()
                                  .Set("range", lines.range({0, document.text.size()}, utf8))
                                  .Set("newText", Json::String(*result)));
}
std::vector<std::string> Server::split_lines(const std::string& text) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        if (end == std::string::npos) {
            result.push_back(text.substr(start));
            break;
        }
        result.push_back(text.substr(start, end - start + 1));
        start = end + 1;
    }
    return result;
}
Json Server::range_formatting(const Document& document, const Json& params) {
    const auto* range = params.Get("range");
    if (!range) {
        return Json::Array();
    }
    auto result = formatted(document);
    if (!result || *result == document.text) {
        return Json::Array();
    }
    // The whole document is formatted once; the edit is accepted only when every changed
    // line lies inside the requested range.
    const auto before = split_lines(document.text), after = split_lines(*result);
    size_t prefix = 0;
    while (prefix < before.size() && prefix < after.size() && before[prefix] == after[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    while (suffix < before.size() - prefix && suffix < after.size() - prefix &&
           before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
        ++suffix;
    }
    const LineIndex lines(document.text);
    const auto first = lines.offset(range->Get("start"), utf8);
    const auto last = lines.offset(range->Get("end"), utf8);
    size_t changed_start = 0;
    for (size_t i = 0; i < prefix; ++i) {
        changed_start += before[i].size();
    }
    size_t changed_end = document.text.size();
    for (size_t i = 0; i < suffix; ++i) {
        changed_end -= before[before.size() - 1 - i].size();
    }
    const auto allowed_end = [&](size_t offset) {
        const auto end = offset + line_rest(document.text, offset);
        return end < document.text.size() ? end + 1 : end;
    };
    if (!first || !last || changed_start < line_start(document.text, *first) ||
        changed_end > allowed_end(*last)) {
        show_message(3, "Agni range formatting would change lines outside the selection; "
                        "use document formatting");
        return Json::Array();
    }
    std::string replacement;
    for (size_t i = prefix; i < after.size() - suffix; ++i) {
        replacement += after[i];
    }
    return Json::Array().Push(Json::Object()
                                  .Set("range", lines.range({changed_start, changed_end}, utf8))
                                  .Set("newText", Json::String(replacement)));
}
size_t Server::line_start(const std::string& text, size_t offset) {
    while (offset > 0 && text[offset - 1] != '\n') {
        --offset;
    }
    return offset;
}
size_t Server::line_rest(const std::string& text, size_t offset) {
    const auto end = text.find('\n', offset);
    return (end == std::string::npos ? text.size() : end) - offset;
}
} // namespace crux::lsp
