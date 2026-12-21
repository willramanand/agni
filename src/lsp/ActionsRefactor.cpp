#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsp/Documents.hpp"
#include "lsp/NavigationConformance.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Unit.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis, size_t from, size_t to)
{
    const auto& source = *analysis.m_Source;
    const auto& text = source.m_Text;
    // Doc-check warnings of the open file (D347, D377): W0701 turns the stray
    // `///` block into plain `//` comments; a tag the check rejects (W0703
    // @returns on nothing, W0707 unknown tag, E0702 bad @param) is removed with
    // its continuation lines (the `///` lines up to the next tag or the block
    // end, as the doc parser groups them).
    const auto k_LineStart = [&](size_t at)
    {
        while (at > 0 && text[at - 1] != '\n')
        {
            --at;
        }
        return at;
    };
    const auto k_FirstNonBlank = [&](size_t at)
    {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
        {
            ++at;
        }
        return at;
    };
    for (const auto& warning : source.m_Warnings)
    {
        const auto k_Span = warning.m_Span;
        if (k_Span.m_End < from || k_Span.m_Start > to || k_Span.m_End > text.size() || k_Span.m_Start >= k_Span.m_End)
        {
            continue;
        }
        if (warning.m_Code == "W0920" && warning.m_Fix)
        {
            sink.m_Emit("Rewrite as a range `for`", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0921" && warning.m_Fix)
        {
            sink.m_Emit("Remove redundant cast", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0923" && warning.m_Fix)
        {
            sink.m_Emit("Prefix unused variable with '_'", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0924" && warning.m_Fix)
        {
            sink.m_Emit("Prefix unused parameter with '_'", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0929" && warning.m_Fix)
        {
            sink.m_Emit("Narrow receiver view", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0922" && warning.m_Fix)
        {
            const auto& fix = *warning.m_Fix;
            // Include the line break only when the edit removes the whole line.
            auto removed = warning.EditRange(k_Span);
            const auto k_Start = k_LineStart(removed.m_Start);
            auto end = removed.m_End;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r'))
            {
                ++end;
            }
            if (k_FirstNonBlank(k_Start) == removed.m_Start && (end == text.size() || text[end] == '\n'))
            {
                removed = {k_Start, end == text.size() ? end : end + 1};
            }
            sink.m_Emit("Remove unused import", source.m_Path, text, {{removed, fix}}, true);
        }
        else if (warning.m_Code == "W0701")
        {
            std::vector<std::pair<Span, std::string>> edits;
            for (auto at = k_Span.m_Start; at < k_Span.m_End;)
            {
                const auto k_Mark = k_FirstNonBlank(at);
                if (text.compare(k_Mark, 3, "///") == 0)
                {
                    edits.emplace_back(Span{k_Mark, k_Mark + 3}, "//");
                }
                const auto k_Next = text.find('\n', k_Mark);
                if (k_Next == std::string::npos)
                {
                    break;
                }
                at = k_Next + 1;
            }
            if (!edits.empty())
            {
                sink.m_Emit("Make it a plain comment", source.m_Path, text, std::move(edits), true);
            }
        }
        else if (warning.m_Code == "W0703" || warning.m_Code == "W0707" || warning.m_Code == "E0702")
        {
            const auto k_Start = k_LineStart(k_Span.m_Start);
            const auto k_Own = k_FirstNonBlank(k_Start);
            if (text.compare(k_Own, 3, "///") != 0)
            {
                continue; // a tag not at the start of its doc line: leave it
            }
            auto end = text.find('\n', k_Span.m_Start);
            end = end == std::string::npos ? text.size() : end + 1;
            bool fence = false;
            while (end < text.size())
            {
                const auto k_Mark = k_FirstNonBlank(end);
                if (text.compare(k_Mark, 3, "///") != 0)
                {
                    break; // the block ends
                }
                const auto k_Rest = k_FirstNonBlank(k_Mark + 3);
                if (text.compare(k_Rest, 3, "```") == 0)
                {
                    fence = !fence;
                }
                if (!fence && k_Rest + 1 < text.size() && text[k_Rest] == '@' &&
                    std::isalpha(static_cast<unsigned char>(text[k_Rest + 1])))
                {
                    break; // the next tag
                }
                const auto k_Next = text.find('\n', k_Mark);
                end = k_Next == std::string::npos ? text.size() : k_Next + 1;
            }
            const auto k_TagEnd = text.find_first_of(" \t\r\n", k_Span.m_Start);
            const auto k_Tag = text.substr(k_Span.m_Start, std::min(k_TagEnd, k_Span.m_End) - k_Span.m_Start);
            sink.m_Emit("Remove the " + k_Tag + " tag", source.m_Path, text, {{Span{k_Start, end}, ""}}, true);
        }
    }
}

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis, const Unit& root, size_t from, size_t to)
{
    if (!analysis.m_Program || analysis.m_Layout.m_Tokens.empty())
    {
        return;
    }
    const auto& source = *analysis.m_Source;
    const auto& text = source.m_Text;
    const auto& lexed = analysis.m_Layout.m_Tokens;
    for (const auto& f : root.m_Module.m_Functions)
    {
        if (!f.m_PublicSymbol || f.m_ReceiverViewWritten || !f.m_InferredReceiverView.m_Active ||
            f.m_Parameters.empty() || f.m_Span.m_Start >= f.m_Span.m_End)
        {
            continue;
        }
        const size_t k_HeaderEnd = f.m_Body ? f.m_Body->m_Span.m_Start : f.m_Span.m_End;
        if (to < f.m_Span.m_Start || from > k_HeaderEnd)
        {
            continue;
        }
        const std::string k_Suffix = FormatReceiverView(*analysis.m_Program, f, f.m_InferredReceiverView);
        if (k_Suffix.empty())
        {
            continue;
        }
        if (HasSynthesizedSelfParam(f) && !f.m_Parameters.front().m_Pinning)
        {
            if (f.m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared &&
                f.m_WrittenReceiverMode != Function::WrittenReceiverMode::Mutable)
            {
                continue;
            }
            const auto k_Dot = f.m_Name.rfind('.');
            if (k_Dot == std::string::npos || k_Dot == 0)
            {
                continue;
            }
            const auto k_Owner = f.m_OwnerGenerics > 0 ? std::string("Self") : f.m_Name.substr(0, k_Dot);
            const auto k_Start = std::partition_point(lexed.begin(), lexed.end(),
                                                      [&](const Agni::Token& t)
                                                      {
                                                          return t.m_Span.m_Start < f.m_Span.m_Start;
                                                      });
            auto fnTok = lexed.end();
            auto openParen = lexed.end();
            for (auto t = k_Start; t != lexed.end() && t->m_Span.m_Start < k_HeaderEnd; ++t)
            {
                if (fnTok == lexed.end() && t->m_Text == "fn")
                {
                    fnTok = t;
                }
                else if (fnTok != lexed.end() && t->m_Text == "(")
                {
                    openParen = t;
                    break;
                }
            }
            if (fnTok == lexed.end() || openParen == lexed.end() || openParen->m_Span.m_End > text.size())
            {
                continue;
            }
            std::vector<std::pair<Span, std::string>> edits;
            const bool k_Mut = f.m_WrittenReceiverMode == Function::WrittenReceiverMode::Mutable;
            if (k_Mut)
            {
                if (fnTok != lexed.begin() && fnTok[-1].m_Text == "mut" &&
                    fnTok[-1].m_Span.m_Start <= fnTok->m_Span.m_Start)
                {
                    edits.emplace_back(Span{fnTok[-1].m_Span.m_Start, fnTok->m_Span.m_Start}, "");
                }
                else
                {
                    continue;
                }
            }
            std::string inserted = "self: ";
            inserted += (k_Mut ? "&mut " : "&");
            inserted += k_Owner;
            inserted += k_Suffix;
            if (f.m_Parameters.size() > 1)
            {
                inserted += ", ";
            }
            edits.emplace_back(Span{openParen->m_Span.m_End, openParen->m_Span.m_End}, std::move(inserted));
            sink.m_Emit("Write inferred receiver view", source.m_Path, text, std::move(edits), false);
            continue;
        }
        const size_t k_SearchFrom = f.m_Parameters[0].m_Span.m_End;
        auto it = std::partition_point(lexed.begin(), lexed.end(),
                                       [&](const Agni::Token& t)
                                       {
                                           return t.m_Span.m_Start < k_SearchFrom;
                                       });
        if (it == lexed.end() || it->m_Text != ":")
        {
            continue;
        }
        ++it;
        size_t depth = 0;
        std::optional<size_t> insertAt;
        for (; it != lexed.end() && it->m_Span.m_Start < k_HeaderEnd; ++it)
        {
            if (depth == 0 && (it->m_Text == "," || it->m_Text == ")"))
            {
                break;
            }
            if (it->m_Text == "(" || it->m_Text == "[" || it->m_Text == "<")
            {
                ++depth;
            }
            else if (it->m_Text == ")" || it->m_Text == "]")
            {
                if (depth > 0)
                {
                    --depth;
                }
            }
            else if (!it->m_Text.empty() && it->m_Text[0] == '>')
            {
                for (const char k_C : it->m_Text)
                {
                    if (k_C == '>' && depth > 0)
                    {
                        --depth;
                    }
                    else
                    {
                        break;
                    }
                }
            }
            insertAt = it->m_Span.m_End;
        }
        if (!insertAt || *insertAt > text.size())
        {
            continue;
        }
        sink.m_Emit("Write inferred receiver view", source.m_Path, text, {{Span{*insertAt, *insertAt}, k_Suffix}},
                    false);
    }
}

} // namespace Agni::Lsp
