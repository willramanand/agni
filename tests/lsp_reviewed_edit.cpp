// The server consumes only a complete compiler edit for the current snapshot.
#include "lsp/ReviewedEdit.hpp"

#include <cstdio>
#include <exception>

namespace {
int run() {
    const std::string text = "// \xf0\x9f\x98\x80\r\ntake(x)";
    const auto at = text.find('x');
    Agni::Diagnostic d{"E0205", "original", {at, at + 1}, std::nullopt};
    Agni::lsp::ReviewedEdits current("case.agni", text);
    auto& facts = d.m_Facts.emplace("proven", "move.consuming-argument", "pass-by-value");
    auto& fix =
        facts.m_Reviews.emplace_back("Insert explicit 'move'", "case.agni", Agni::sha256_hex(text));
    if (current.Matches(fix)) {
        return 1;
    }
    fix.m_Edits = {{{at, at}, "move "}};
    if (!current.Matches(fix)) {
        return 2;
    }
    d.m_Message = "completely different wording";
    if (!current.Matches(fix)) {
        return 3;
    }
    if (Agni::lsp::ReviewedEdits("other.agni", text).Matches(fix) ||
        Agni::lsp::ReviewedEdits("case.agni", "// new text\r\ntake(x)").Matches(fix)) {
        return 4;
    }
    for (const auto range : {Agni::Span{4, 4}, Agni::Span{0, 4}, Agni::Span{8, 8},
                             Agni::Span{at, 0}, Agni::Span{at, text.size() + 1}}) {
        fix.m_Edits.front().first = range;
        if (current.Matches(fix)) {
            std::fprintf(stderr, "invalid edit accepted: %zu..%zu\n", range.m_Start, range.m_End);
            return 5;
        }
    }
    fix.m_Edits = {{{at, at}, "first"}, {{at + 1, at + 1}, "second"}};
    if (!current.Matches(fix)) {
        return 6;
    }
    for (const auto range : {Agni::Span{at, at}, Agni::Span{at, at + 1}, Agni::Span{0, 1},
                             Agni::Span{at + 1, text.size() + 1}}) {
        fix.m_Edits.back().first = range;
        if (current.Matches(fix)) {
            return 7;
        }
    }
    fix.m_Edits = {{{0, at + 1}, "first"}, {{at, at}, "second"}};
    if (current.Matches(fix)) {
        return 8;
    }
    fix.m_Edits = {{{at, at}, "move "}};
    fix.m_OriginalSha256.clear();
    return current.Matches(fix) ? 9 : 0;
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
