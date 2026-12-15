// The server consumes only a complete compiler edit for the current snapshot.
#include "lsp/reviewed_edit.hpp"

#include <cstdio>
#include <exception>

namespace {
int run() {
    const std::string text = "// \xf0\x9f\x98\x80\r\ntake(x)";
    const auto at = text.find('x');
    crux::Diagnostic d{"E0205", "original", {at, at + 1}, std::nullopt};
    crux::lsp::ReviewedEdits current("case.agni", text);
    auto& facts = d.facts.emplace("proven", "move.consuming-argument", "pass-by-value");
    auto& fix =
        facts.reviews.emplace_back("Insert explicit 'move'", "case.agni", crux::sha256_hex(text));
    if (current.matches(fix)) {
        return 1;
    }
    fix.edits = {{{at, at}, "move "}};
    if (!current.matches(fix)) {
        return 2;
    }
    d.message = "completely different wording";
    if (!current.matches(fix)) {
        return 3;
    }
    if (crux::lsp::ReviewedEdits("other.agni", text).matches(fix) ||
        crux::lsp::ReviewedEdits("case.agni", "// new text\r\ntake(x)").matches(fix)) {
        return 4;
    }
    for (const auto range : {crux::Span{4, 4}, crux::Span{0, 4}, crux::Span{8, 8},
                             crux::Span{at, 0}, crux::Span{at, text.size() + 1}}) {
        fix.edits.front().first = range;
        if (current.matches(fix)) {
            std::fprintf(stderr, "invalid edit accepted: %zu..%zu\n", range.start, range.end);
            return 5;
        }
    }
    fix.edits = {{{at, at}, "first"}, {{at + 1, at + 1}, "second"}};
    if (!current.matches(fix)) {
        return 6;
    }
    for (const auto range : {crux::Span{at, at}, crux::Span{at, at + 1}, crux::Span{0, 1},
                             crux::Span{at + 1, text.size() + 1}}) {
        fix.edits.back().first = range;
        if (current.matches(fix)) {
            return 7;
        }
    }
    fix.edits = {{{0, at + 1}, "first"}, {{at, at}, "second"}};
    if (current.matches(fix)) {
        return 8;
    }
    fix.edits = {{{at, at}, "move "}};
    fix.original_sha256.clear();
    return current.matches(fix) ? 9 : 0;
}
} // namespace

int main() {
    try {
        return run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "lsp-reviewed-edit: %s\n", error.what());
        return 7;
    }
}
