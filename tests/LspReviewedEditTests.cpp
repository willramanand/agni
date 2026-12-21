// The server consumes only a complete compiler edit for the current snapshot.
#include "lsp/ReviewedEdit.hpp"

#include <cstdio>
#include <exception>

namespace
{
auto Run() -> int
{
    const std::string k_Text = "// \xf0\x9f\x98\x80\r\ntake(x)";
    const auto k_At = k_Text.find('x');
    Agni::Diagnostic d{"E0205", "original", {k_At, k_At + 1}, std::nullopt};
    Agni::Lsp::ReviewedEdits current("case.agni", k_Text);
    auto& facts = d.m_Facts.emplace("proven", "move.consuming-argument", "pass-by-value");
    auto& fix = facts.m_Reviews.emplace_back("Insert explicit 'move'", "case.agni", Agni::Sha256Hex(k_Text));
    if (current.Matches(fix))
    {
        return 1;
    }
    fix.m_Edits = {{{k_At, k_At}, "move "}};
    if (!current.Matches(fix))
    {
        return 2;
    }
    d.m_Message = "completely different wording";
    if (!current.Matches(fix))
    {
        return 3;
    }
    if (Agni::Lsp::ReviewedEdits("other.agni", k_Text).Matches(fix) ||
        Agni::Lsp::ReviewedEdits("case.agni", "// new text\r\ntake(x)").Matches(fix))
    {
        return 4;
    }
    for (const auto k_Range : {Agni::Span{4, 4}, Agni::Span{0, 4}, Agni::Span{8, 8}, Agni::Span{k_At, 0},
                               Agni::Span{k_At, k_Text.size() + 1}})
    {
        fix.m_Edits.front().first = k_Range;
        if (current.Matches(fix))
        {
            std::fprintf(stderr, "invalid edit accepted: %zu..%zu\n", k_Range.m_Start, k_Range.m_End);
            return 5;
        }
    }
    fix.m_Edits = {{{k_At, k_At}, "first"}, {{k_At + 1, k_At + 1}, "second"}};
    if (!current.Matches(fix))
    {
        return 6;
    }
    for (const auto k_Range : {Agni::Span{k_At, k_At}, Agni::Span{k_At, k_At + 1}, Agni::Span{0, 1},
                               Agni::Span{k_At + 1, k_Text.size() + 1}})
    {
        fix.m_Edits.back().first = k_Range;
        if (current.Matches(fix))
        {
            return 7;
        }
    }
    fix.m_Edits = {{{0, k_At + 1}, "first"}, {{k_At, k_At}, "second"}};
    if (current.Matches(fix))
    {
        return 8;
    }
    fix.m_Edits = {{{k_At, k_At}, "move "}};
    fix.m_OriginalSha256.clear();
    return current.Matches(fix) ? 9 : 0;
}
} // namespace

auto main() -> int
{
    try
    {
        return Run();
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "lsp-reviewed-edit: %s\n", error.what());
        return 7;
    }
}
