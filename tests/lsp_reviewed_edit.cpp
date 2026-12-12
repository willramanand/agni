// The server consumes only a complete compiler edit for the current snapshot.
#include "lsp/reviewed_edit.hpp"

#include <cstdio>
#include <exception>

namespace {
int run() {
    const std::string text = "// \xf0\x9f\x98\x80\r\ntake(x)";
    const auto at = text.find('x');
    crux::Diagnostic d{"E0205", "original", {at, at + 1}, std::nullopt};
    crux::lsp::ReviewedEdits current("case.cx", text);
    if (current.matching(d)) {
        return 1;
    }
    auto& facts = d.facts.emplace("proven", "move.consuming-argument", "pass-by-value");
    facts.review = crux::ReviewedEdit{
        "Insert explicit 'move'", "case.cx", crux::sha256_hex(text), {at, at}, "move "};
    const auto* expected = &*facts.review;
    if (current.matching(d) != expected) {
        return 2;
    }
    d.message = "completely different wording";
    if (current.matching(d) != expected) {
        return 3;
    }
    if (crux::lsp::ReviewedEdits("other.cx", text).matching(d) ||
        crux::lsp::ReviewedEdits("case.cx", "// new text\r\ntake(x)").matching(d)) {
        return 4;
    }
    for (const auto range : {crux::Span{4, 4}, crux::Span{0, 4}, crux::Span{8, 8},
                             crux::Span{at, 0}, crux::Span{at, text.size() + 1}}) {
        facts.review->bytes = range;
        if (current.matching(d)) {
            std::fprintf(stderr, "invalid edit accepted: %zu..%zu\n", range.start, range.end);
            return 5;
        }
    }
    facts.review->bytes = {at, at};
    facts.review->original_sha256.clear();
    return current.matching(d) ? 6 : 0;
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
