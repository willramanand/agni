#include "lsp/TextScan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "lsp/Bounds.hpp"

namespace Agni::Lsp
{
namespace
{
auto WordStart(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
auto WordChar(char c) -> bool
{
    return WordStart(c) || (c >= '0' && c <= '9');
}
auto CloserOf(char open) -> char
{
    return open == '(' ? ')' : open == '[' ? ']' : '}';
}
// A stray or mismatched closer looks this far down the open frames for its
// opener; deeper means it is ignored (bounds the work on `{{{{...)))))` text).
constexpr size_t k_CloserSearchDepth = 16;
} // namespace

auto TextScan::TokenAt(size_t offset) const -> const ScanToken*
{
    auto at = std::partition_point(m_Tokens.begin(), m_Tokens.end(),
                                   [&](const ScanToken& token)
                                   {
                                       return token.m_Span.m_Start < offset;
                                   });
    if (at == m_Tokens.begin())
    {
        return nullptr;
    }
    const auto& token = *--at;
    const bool k_Extends = token.m_Kind == ScanToken::Kind::LineComment || !token.m_Closed;
    return offset < token.m_Span.m_End || (k_Extends && offset == token.m_Span.m_End) ? &token : nullptr;
}

auto TextScan::CodeEndBefore(const std::string& text, size_t at, size_t floor) const -> size_t
{
    at = std::min(at, text.size());
    while (at > floor)
    {
        // Consume a comment ending right here before trimming trailing
        // whitespace, so trailing spaces/tabs inside a line comment do not
        // detach `at` from the comment endpoint (CR-263).
        auto after = std::partition_point(m_Tokens.begin(), m_Tokens.end(),
                                          [&](const ScanToken& t)
                                          {
                                              return t.m_Span.m_Start < at;
                                          });
        if (after != m_Tokens.begin())
        {
            const auto& token = *--after;
            if (token.m_Kind != ScanToken::Kind::String && token.m_Span.m_End == at && token.m_Span.m_Start >= floor)
            {
                at = token.m_Span.m_Start;
                continue;
            }
        }
        const char k_C = text[at - 1];
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n' || k_C == '\f' || k_C == '\v')
        {
            --at;
            continue;
        }
        break;
    }
    return at;
}

auto ScanText(const std::string& text, const std::vector<size_t>& probes) -> TextScan
{
    TextScan out;
    out.m_Innermost.assign(probes.size(), -1);
    const size_t k_Size = text.size();
    if (k_Size >= TextScan::k_Unclosed - 1)
    {
        out.m_Truncated = true;
        out.m_Innermost.assign(probes.size(), TextScan::k_Unseen);
        out.m_CutBegin.assign(2, 0);
        return out;
    }
    struct Raw
    {
        int32_t m_Frame;
        ScanCut m_Cut;
    };
    std::vector<Raw> raw;
    std::vector<int32_t> stack;
    size_t probe = 0;
    size_t items = 0;
    std::optional<size_t> importStart;
    const auto k_Top = [&]
    {
        return stack.empty() ? int32_t{-1} : stack.back();
    };
    const auto k_Settle = [&](size_t before)
    {
        while (probe < probes.size() && probes[probe] < before)
        {
            out.m_Innermost[probe++] = k_Top();
        }
    };
    const auto k_Cut = [&](size_t end, size_t next, bool comma)
    {
        raw.push_back({k_Top(), {static_cast<uint32_t>(end), static_cast<uint32_t>(next), comma}});
        ++items;
    };
    size_t i = 0;
    size_t failedQuoteEnd = 0;
    while (i < k_Size)
    {
        if (items > k_MaxScanItems)
        {
            out.m_Truncated = true;
            break;
        }
        const char k_C = text[i];
        size_t next = i + 1;
        if (text.compare(i, 2, "//") == 0)
        {
            const auto k_Line = text.find('\n', i);
            next = k_Line == std::string::npos ? k_Size : k_Line;
            auto end = next;
            if (end > i && text[end - 1] == '\r')
            {
                --end;
            }
            out.m_Tokens.push_back({ScanToken::Kind::LineComment, {i, end}, true});
            ++items;
            k_Settle(next);
        }
        else if (text.compare(i, 2, "/*") == 0)
        {
            const auto k_Close = text.find("*/", i + 2);
            const bool k_Closed = k_Close != std::string::npos;
            next = k_Closed ? k_Close + 2 : k_Size;
            out.m_Tokens.push_back({ScanToken::Kind::BlockComment, {i, next}, k_Closed});
            ++items;
            k_Settle(next);
        }
        else if (k_C == '"')
        {
            size_t j = i + 1;
            while (j < k_Size && text[j] != '"' && text[j] != '\n' && text[j] != '\r')
            {
                // An escape never takes the line break: the literal ends at the
                // newline, as in the lexer.
                const bool k_Escape = text[j] == '\\' && j + 1 < k_Size && text[j + 1] != '\n' && text[j + 1] != '\r';
                j += k_Escape ? 2 : 1;
            }
            j = std::min(j, k_Size);
            const bool k_Closed = j < k_Size && text[j] == '"';
            next = k_Closed ? j + 1 : j;
            out.m_Tokens.push_back({ScanToken::Kind::String, {i, next}, k_Closed});
            ++items;
            k_Settle(next);
        }
        else if (k_C == '\'')
        {
            // A char literal ('"', '\'', '{'): skipped like the lexer's
            // ScanCharLiteral, so the quote / bracket inside opens nothing
            // (c-debt-batch3). Unclosed on its line -> one stray byte.
            // Any later '\'' visited before `failedQuoteEnd` lies on the same
            // failed suffix (it was skipped as an escaped quote), so probing it
            // would rescan to the same line end (CR-270).
            if (i < failedQuoteEnd)
            {
                next = i + 1;
            }
            else
            {
                size_t j = i + 1;
                while (j < k_Size && text[j] != '\'' && text[j] != '\n' && text[j] != '\r')
                {
                    j += text[j] == '\\' && j + 1 < k_Size && text[j + 1] != '\n' && text[j + 1] != '\r' ? 2 : 1;
                }
                if (j < k_Size && text[j] == '\'')
                {
                    next = j + 1;
                }
                else
                {
                    failedQuoteEnd = j;
                    next = i + 1;
                }
            }
            k_Settle(next);
        }
        else if (WordStart(k_C) || (k_C >= '0' && k_C <= '9'))
        {
            size_t j = i;
            while (j < k_Size && WordChar(text[j]))
            {
                ++j;
            }
            next = j;
            k_Settle(next);
            if (stack.empty() && !importStart && text.compare(i, j - i, "import") == 0 && j - i == 6)
            {
                importStart = i;
            }
        }
        else
        {
            k_Settle(next);
            if (k_C == '(' || k_C == '[' || k_C == '{')
            {
                out.m_Frames.push_back({k_C, static_cast<uint32_t>(i), TextScan::k_Unclosed, k_Top()});
                stack.push_back(static_cast<int32_t>(out.m_Frames.size() - 1));
                ++items;
            }
            else if (k_C == ')' || k_C == ']' || k_C == '}')
            {
                const size_t k_Reach = std::min(stack.size(), k_CloserSearchDepth);
                for (size_t depth = 0; depth < k_Reach; ++depth)
                {
                    auto& frame = out.m_Frames[static_cast<size_t>(stack[stack.size() - 1 - depth])];
                    if (CloserOf(frame.m_Open) == k_C)
                    {
                        frame.m_End = static_cast<uint32_t>(i);
                        stack.resize(stack.size() - 1 - depth); // unclosed inner frames stay open-ended
                        if (k_C == '}')
                        {
                            k_Cut(i + 1, i + 1,
                                  false); // the block ends a statement of its parent
                        }
                        break;
                    }
                }
            }
            else if (k_C == ';' || k_C == ',')
            {
                k_Cut(i, i + 1, k_C == ',');
                if (k_C == ';' && stack.empty() && importStart)
                {
                    out.m_Imports.push_back({*importStart, i + 1});
                    importStart.reset();
                }
            }
        }
        i = next;
    }
    if (out.m_Truncated)
    {
        // Past the stop the frames are unknown: not "document level", which would
        // let a caller treat a probe deep inside unseen brackets as top-level text.
        std::fill(out.m_Innermost.begin() + static_cast<std::ptrdiff_t>(probe), out.m_Innermost.end(),
                  TextScan::k_Unseen);
    }
    else
    {
        k_Settle(SIZE_MAX);
    }
    if (importStart && !out.m_Truncated)
    {
        out.m_Imports.push_back({*importStart, k_Size});
    }
    // Group the cuts by frame (stable: still in text order within a frame).
    out.m_CutBegin.assign(out.m_Frames.size() + 2, 0);
    for (const auto& entry : raw)
    {
        ++out.m_CutBegin[static_cast<size_t>(entry.m_Frame) + 2];
    }
    for (size_t f = 1; f < out.m_CutBegin.size(); ++f)
    {
        out.m_CutBegin[f] += out.m_CutBegin[f - 1];
    }
    out.m_SortedCuts.resize(raw.size());
    std::vector<uint32_t> fill(out.m_CutBegin.begin(), out.m_CutBegin.end() - 1);
    for (const auto& entry : raw)
    {
        out.m_SortedCuts[fill[static_cast<size_t>(entry.m_Frame) + 1]++] = entry.m_Cut;
    }
    return out;
}
} // namespace Agni::Lsp
