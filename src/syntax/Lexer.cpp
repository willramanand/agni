#include "syntax/Lexer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/DepthLimits.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Function.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/Parser.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni
{

using SyntaxInternal::Alpha;
using SyntaxInternal::Digit;
using SyntaxInternal::InterpolationScans;
using SyntaxInternal::TryLexRange;
using SyntaxInternal::TryScanInterpolated;

// L-7 slice 1 (D1065): `reflect` is contextual (only before `struct` / `c
// struct`), so the std module path `std::reflect` is a plain name.
auto ReservedWord(std::string_view word) -> bool
{
    static constexpr size_t k_MinLen = 2;
    static constexpr size_t k_MaxLen = 9;
    static constexpr std::array<std::string_view, 40> k_Reserved = {
        "as",     "async",     "await",  "break",  "const",  "continue", "defer", "discard", "distinct", "drop",
        "else",   "enum",      "export", "extern", "fails",  "false",    "fn",    "for",     "if",       "impl",
        "import", "interface", "let",    "match",  "module", "move",     "mut",   "new",     "null",     "own",
        "pub",    "return",    "static", "struct", "true",   "try",      "type",  "unsafe",  "var",      "while"};
    static_assert(std::ranges::is_sorted(k_Reserved));
    static_assert(std::ranges::adjacent_find(k_Reserved) == k_Reserved.end());
    static_assert(std::ranges::all_of(k_Reserved,
                                      [](std::string_view reserved)
                                      {
                                          return reserved.size() >= k_MinLen && reserved.size() <= k_MaxLen;
                                      }));
    if (word.size() < k_MinLen || word.size() > k_MaxLen)
    {
        return false;
    }
    return std::ranges::binary_search(k_Reserved, word);
}
auto ValidIdentifier(std::string_view word) -> bool
{
    if (word.empty() || !Alpha(word.front()) || ReservedWord(word))
    {
        return false;
    }
    return std::all_of(word.begin(), word.end(),
                       [](char c)
                       {
                           return Alpha(c) || Digit(c);
                       });
}

namespace SyntaxInternal
{
static void FailLex(Source& s, std::string code, std::string message, Span span)
{
    RecordFailure(s, Diagnostic{std::move(code), std::move(message), span, s.Locate(span)});
}
// Extent of the raw literal `"""..."""` starting at `start`
// (history.md#string-format F0): from the opening run N to the next run of
// exactly N quotes (a longer run = E0007). DecodeText checks the shape and the
// indentation rule.
static auto ScanRawText(Source& s, size_t start, size_t& endOut) -> bool
{
    const size_t k_N = s.m_Text.size();
    size_t i = start;
    size_t quotes = 0;
    while (i < k_N && s.m_Text[i] == '"')
    {
        ++i, ++quotes;
    }
    for (;;)
    {
        if (i >= k_N)
        {
            FailLex(s, "E0007", "unterminated raw text literal", {start, i});
            return false;
        }
        if (s.m_Text[i] != '"')
        {
            ++i;
            continue;
        }
        size_t run = 0;
        while (i < k_N && s.m_Text[i] == '"')
        {
            ++i, ++run;
        }
        if (run > quotes)
        {
            FailLex(s, "E0007", "a raw text literal closes with exactly as many quotes as it opens", {i - run, i});
            return false;
        }
        if (run == quotes)
        {
            endOut = i;
            return true;
        }
    }
}
// Extent of the one-line literal `"..."` starting at `start`.
static auto ScanPlainText(Source& s, size_t start, size_t& endOut) -> bool
{
    const size_t k_N = s.m_Text.size();
    size_t i = start + 1;
    while (i < k_N && s.m_Text[i] != '"')
    {
        if (s.m_Text[i] == '\r' || s.m_Text[i] == '\n')
        {
            FailLex(s, "E0007", "a text literal cannot contain an unescaped newline", {start, i});
            return false;
        }
        if (s.m_Text[i] == '\\')
        {
            if (++i >= k_N)
            {
                break;
            }
            if (s.m_Text[i] == '\r' || s.m_Text[i] == '\n')
            {
                FailLex(s, "E0007", "a text escape cannot continue across a newline", {start, i});
                return false;
            }
        }
        ++i;
    }
    if (i == k_N)
    {
        FailLex(s, "E0007", "unterminated text literal", {start, i});
        return false;
    }
    endOut = i + 1;
    return true;
}
// Uses the real parser's generic type-argument boundaries (`AngleOpen` / `AngleClose`)
// to distinguish generic-argument commas from the hole's `,alignment` separator.
static auto FindSplitComma(const Source& s, size_t exprStart, size_t exprLimit,
                           const std::vector<size_t>& candidateCommas, size_t fallback, size_t nesting) -> size_t
{
    if (candidateCommas.empty())
    {
        return fallback;
    }
    const std::string_view k_Slice(s.m_Text.data() + exprStart, exprLimit - exprStart);
    const size_t k_Limit = GetDepthLimits().m_Nesting;
    if (k_Slice.find('<') == std::string_view::npos || nesting >= k_Limit)
    {
        return candidateCommas.front();
    }
    static thread_local size_t splitScanDepth = 0;
    if (splitScanDepth >= k_Limit)
    {
        return candidateCommas.front();
    }
    struct DepthGuard
    {
        size_t& m_Depth;
        explicit DepthGuard(size_t& depth) noexcept : m_Depth(depth)
        {
            ++m_Depth;
        }
        ~DepthGuard() noexcept
        {
            --m_Depth;
        }
        DepthGuard(const DepthGuard&) = delete;
        auto operator=(const DepthGuard&) -> DepthGuard& = delete;
        DepthGuard(DepthGuard&&) = delete;
        auto operator=(DepthGuard&&) -> DepthGuard& = delete;
    };
    const DepthGuard k_Guard(splitScanDepth);
    static constexpr std::string_view k_Prefix = "{\n";
    static constexpr std::string_view k_Suffix = "\n;}";
    std::string wrapped;
    wrapped.reserve(k_Prefix.size() + k_Slice.size() + k_Suffix.size());
    wrapped.append(k_Prefix);
    wrapped.append(k_Slice);
    wrapped.append(k_Suffix);
    Source scratch{s.m_Path, std::move(wrapped), {}};
    std::vector<Token> tokens;
    InterpolationScans localScans;
    if (!TryLexRange(scratch, 0, scratch.m_Text.size(), nullptr, tokens, &localScans))
    {
        return candidateCommas.front();
    }
    SyntaxLayout layout;
    AstArena arena;
    const AstArenaScope k_ArenaScope(&arena);
    Parser parser(scratch, tokens, &layout);
    Function dummy;
    dummy.m_BodyPortable = true;
    (void)parser.ParseLazyBody(dummy);
    size_t roleIdx = 0;
    size_t angleDepth = 0;
    for (const size_t k_Comma : candidateCommas)
    {
        const size_t k_Mapped = k_Prefix.size() + (k_Comma - exprStart);
        while (roleIdx < layout.m_Roles.size() && layout.m_Roles[roleIdx].first < k_Mapped)
        {
            const auto k_Role = layout.m_Roles[roleIdx].second;
            if (k_Role == SyntaxLayout::Role::AngleOpen)
            {
                ++angleDepth;
            }
            else if (k_Role == SyntaxLayout::Role::AngleClose && angleDepth > 0)
            {
                --angleDepth;
            }
            ++roleIdx;
        }
        if (angleDepth == 0)
        {
            return k_Comma;
        }
    }
    return fallback;
}
// Hole starting at its `{` (`at`): skips nested literals and brackets, splits
// at `,` / `:` at depth 0 (`::` never splits, D604), format text runs to the
// closing `}` (C#).
static auto ScanHole(Source& s, size_t at, size_t nesting, InterpolationScans* scans, InterpolationHole& out) -> bool
{
    const size_t k_N = s.m_Text.size();
    InterpolationHole hole{at, std::string::npos, 0};
    size_t colonPos = std::string::npos;
    std::vector<size_t> candidateCommas;
    size_t i = at + 1;
    size_t depth = 0;
    for (;;)
    {
        if (i >= k_N)
        {
            FailLex(s, "E0007", "unterminated interpolation hole: expected '}'", {at, i});
            return false;
        }
        const char k_C = s.m_Text[i];
        if (k_C == '/' && i + 1 < k_N && s.m_Text[i + 1] == '/')
        {
            // Comments inside a hole are trivia (C#): their braces and quotes do not
            // count.
            while (i < k_N && s.m_Text[i] != '\n')
            {
                ++i;
            }
        }
        else if (k_C == '/' && i + 1 < k_N && s.m_Text[i + 1] == '*')
        {
            const auto k_End = s.m_Text.find("*/", i + 2);
            if (k_End == std::string::npos)
            {
                FailLex(s, "E0006", "unterminated block comment", {i, k_N});
                return false;
            }
            i = k_End + 2;
        }
        else if (k_C == '$' && i + 1 < k_N && s.m_Text[i + 1] == '"')
        {
            size_t next = 0;
            if (!TryScanInterpolated(s, i, nullptr, nesting + 1, scans, next))
            {
                return false;
            }
            i = next;
        }
        else if (k_C == '"')
        {
            size_t next = 0;
            const bool k_IsRaw = i + 2 < k_N && s.m_Text[i + 1] == '"' && s.m_Text[i + 2] == '"';
            const bool k_Ok = k_IsRaw ? ScanRawText(s, i, next) : ScanPlainText(s, i, next);
            if (!k_Ok)
            {
                return false;
            }
            i = next;
        }
        else if (k_C == '\'' || (k_C == 'b' && i + 1 < k_N && s.m_Text[i + 1] == '\''))
        {
            uint32_t ch = 0;
            if (!TryScanCharLiteral(s, i, ch))
            {
                return false;
            }
        }
        else if (Alpha(k_C))
        {
            while (i < k_N && (Alpha(s.m_Text[i]) || Digit(s.m_Text[i])))
            {
                ++i;
            }
        }
        else if (k_C == '(' || k_C == '[' || k_C == '{')
        {
            ++depth, ++i;
        }
        else if ((k_C == ')' || k_C == ']') && depth > 0)
        {
            --depth, ++i;
        }
        else if (k_C == '}')
        {
            if (depth == 0)
            {
                hole.m_Close = i;
                const size_t k_ExprLimit = colonPos != std::string::npos ? colonPos : i;
                hole.m_Split = FindSplitComma(s, at + 1, k_ExprLimit, candidateCommas, k_ExprLimit, nesting);
                out = hole;
                return true;
            }
            --depth, ++i;
        }
        else if (k_C == ':' && i + 1 < k_N && s.m_Text[i + 1] == ':')
        {
            i += 2;
        }
        else if (depth == 0 && k_C == ':')
        {
            if (colonPos == std::string::npos)
            {
                colonPos = i;
            }
            // Format text: no escapes, runs to the closing brace.
            while (i < k_N && s.m_Text[i] != '}' && s.m_Text[i] != '\n' && s.m_Text[i] != '"')
            {
                ++i;
            }
            if (i >= k_N || s.m_Text[i] != '}')
            {
                FailLex(s, "E0007", "unterminated interpolation format: expected '}'", {at, i});
                return false;
            }
        }
        else if (depth == 0 && k_C == ',')
        {
            candidateCommas.push_back(i++);
        }
        else
        {
            ++i;
        }
    }
}
// Extent of `$"..."` / `$"""..."""` starting at its `$`; records each hole when
// `holes` is set. Text segments: `{{` / `}}` = literal braces, a lone `}` =
// E0007; escapes only in `$"..."`.
static auto ScanInterpolatedBody(Source& s, size_t start, std::vector<InterpolationHole>* holes, size_t depth,
                                 InterpolationScans* scans, size_t& endOut) -> bool
{
    // Holes nest literals (`$"{$"{...}"}"`): the scan recurses per level and the
    // parser re-scans each level, so the shared stack-derived nesting limit
    // bounds both (E0002).
    if (const size_t k_Limit = GetDepthLimits().m_Nesting; depth > k_Limit)
    {
        FailLex(s, "E0002",
                "interpolated literal nesting exceeds the compiler's stack-derived "
                "limit of " +
                    std::to_string(k_Limit) + " levels",
                {start, start + 2});
        return false;
    }
    const size_t k_N = s.m_Text.size();
    size_t i = start + 1;
    size_t quotes = 0;
    while (i < k_N && s.m_Text[i] == '"')
    {
        ++i, ++quotes;
    }
    if (quotes == 2)
    {
        endOut = i; // `$""`: empty
        return true;
    }
    const bool k_Raw = quotes >= 3;
    for (;;)
    {
        if (i >= k_N)
        {
            FailLex(s, "E0007", "unterminated interpolated text literal", {start, i});
            return false;
        }
        const char k_C = s.m_Text[i];
        if (k_C == '"')
        {
            if (!k_Raw)
            {
                endOut = i + 1;
                return true;
            }
            size_t run = 0;
            while (i < k_N && s.m_Text[i] == '"')
            {
                ++i, ++run;
            }
            if (run > quotes)
            {
                FailLex(s, "E0007", "a raw text literal closes with exactly as many quotes as it opens", {i - run, i});
                return false;
            }
            if (run == quotes)
            {
                endOut = i;
                return true;
            }
        }
        else if (!k_Raw && (k_C == '\r' || k_C == '\n'))
        {
            FailLex(s, "E0007", "a text literal cannot contain an unescaped newline", {start, i});
            return false;
        }
        else if (!k_Raw && k_C == '\\')
        {
            ++i;
            if (i >= k_N || s.m_Text[i] == '\r' || s.m_Text[i] == '\n')
            {
                FailLex(s, "E0007", "a text escape cannot continue across a newline", {start, i});
                return false;
            }
            if (s.m_Text[i] == 'u' && i + 1 < k_N && s.m_Text[i + 1] == '{')
            {
                while (i < k_N && s.m_Text[i] != '}' && s.m_Text[i] != '"' && s.m_Text[i] != '\n')
                {
                    ++i;
                }
            }
            ++i;
        }
        else if ((k_C == '{' || k_C == '}') && i + 1 < k_N && s.m_Text[i + 1] == k_C)
        {
            i += 2;
        }
        else if (k_C == '}')
        {
            FailLex(s, "E0007", "a literal '}' in an interpolated text literal is written '}}'", {i, i + 1});
            return false;
        }
        else if (k_C == '{')
        {
            InterpolationHole hole{};
            if (!ScanHole(s, i, depth, scans, hole))
            {
                return false;
            }
            if (holes)
            {
                holes->push_back(hole);
            }
            i = hole.m_Close + 1;
        }
        else
        {
            ++i;
        }
    }
}
auto TryScanInterpolated(Source& s, size_t start, std::vector<InterpolationHole>* holes, size_t depth,
                         InterpolationScans* scans, size_t& endOut) -> bool
{
    if (!scans)
    {
        return ScanInterpolatedBody(s, start, holes, depth, nullptr, endOut);
    }
    if (const auto k_Found = scans->find(start); k_Found != scans->end())
    {
        if (holes)
        {
            *holes = k_Found->second.m_Holes;
        }
        endOut = k_Found->second.m_End;
        return true;
    }
    std::vector<InterpolationHole> own;
    size_t end = 0;
    if (!ScanInterpolatedBody(s, start, &own, depth, scans, end))
    {
        return false;
    }
    if (holes)
    {
        *holes = own;
    }
    scans->emplace(start, InterpolationScan{end, std::move(own)});
    endOut = end;
    return true;
}
static auto MatchMultiCharOperator(std::string_view text, size_t at) noexcept -> size_t
{
    const size_t k_Rem = text.size() - at;
    if (k_Rem < 2)
    {
        return 0;
    }
    const char k_First = text[at];
    const char k_Second = text[at + 1];
    const char k_Third = k_Rem >= 3 ? text[at + 2] : '\0';
    switch (k_First)
    {
    case '<':
        if (k_Second == '<')
        {
            return k_Third == '=' ? 3 : 2;
        }
        return k_Second == '=' ? 2 : 0;
    case '>':
        if (k_Second == '>')
        {
            return k_Third == '=' ? 3 : 2;
        }
        return k_Second == '=' ? 2 : 0;
    case '+':
    case '-':
    case '*':
        if (k_Second == '%')
        {
            return k_Third == '=' ? 3 : 2;
        }
        return k_Second == '=' ? 2 : 0;
    case '.':
        if (k_Second == '.')
        {
            return (k_Third == '.' || k_Third == '=') ? 3 : 2;
        }
        return 0;
    case ':':
        return k_Second == ':' ? 2 : 0;
    case '=':
        return (k_Second == '=' || k_Second == '>') ? 2 : 0;
    case '!':
    case '/':
    case '%':
    case '^':
        return k_Second == '=' ? 2 : 0;
    case '&':
        return (k_Second == '&' || k_Second == '=') ? 2 : 0;
    case '|':
        return (k_Second == '|' || k_Second == '=') ? 2 : 0;
    case '?':
        return k_Second == '?' ? 2 : 0;
    default:
        return 0;
    }
}
auto TryLexRange(Source& s, size_t i, size_t n, std::vector<Trivia>* trivia, std::vector<Token>& out,
                 InterpolationScans* scans) -> bool
{
    out.clear();
    const size_t k_TextSize = s.m_Text.size();
    const size_t k_RangeLen = n > i ? n - i : 0;
    static constexpr size_t k_MaxInitialTokenReserve = size_t{1} << 18U;
    const size_t k_EstimatedTokens = std::min(std::max<size_t>(16, k_RangeLen / 4), k_RangeLen + 1);
    const size_t k_ReserveTokens = std::min(k_EstimatedTokens, k_MaxInitialTokenReserve);
    if (out.capacity() < k_ReserveTokens)
    {
        out.reserve(k_ReserveTokens);
    }
    if (trivia)
    {
        const size_t k_EstimatedTrivia = std::min(k_RangeLen / 4, k_MaxInitialTokenReserve);
        if (k_EstimatedTrivia > 0 && trivia->capacity() - trivia->size() < k_EstimatedTrivia)
        {
            trivia->reserve(trivia->size() + k_EstimatedTrivia);
        }
    }
    std::string decoded;
    while (i < n)
    {
        const char k_C = s.m_Text[i];
        size_t start = i;
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
        {
            ++i;
            while (i < n && (s.m_Text[i] == ' ' || s.m_Text[i] == '\t' || s.m_Text[i] == '\r' || s.m_Text[i] == '\n'))
            {
                ++i;
            }
            if (trivia)
            {
                trivia->push_back({Trivia::Kind::Whitespace, {start, i}});
            }
            continue;
        }
        if (k_C == '/' && i + 1 < k_TextSize && s.m_Text[i + 1] == '/')
        {
            while (i < n && s.m_Text[i] != '\n')
            {
                ++i;
            }
            if (trivia)
            {
                trivia->push_back({Trivia::Kind::LineComment, {start, i}});
            }
            continue;
        }
        if (k_C == '/' && i + 1 < k_TextSize && s.m_Text[i + 1] == '*')
        {
            i += 2;
            const auto k_End = s.m_Text.find("*/", i);
            if (k_End == std::string::npos)
            {
                FailLex(s, "E0006", "unterminated block comment", {start, n});
                return false;
            }
            i = k_End + 2;
            if (trivia)
            {
                trivia->push_back({Trivia::Kind::BlockComment, {start, i}});
            }
            continue;
        }
        Token::Kind kind = Token::Kind::Symbol;
        if (k_C == '$' && i + 1 < k_TextSize && s.m_Text[i + 1] == '"')
        {
            // Interpolated `$"..."` / `$"""..."""` (history.md#string-format F0): one
            // Text token; the parser splits it into text segments and hole
            // expressions.
            kind = Token::Kind::Text;
            if (!TryScanInterpolated(s, start, nullptr, 0, scans, i))
            {
                return false;
            }
        }
        else if (k_C == '"' && i + 2 < k_TextSize && s.m_Text[i + 1] == '"' && s.m_Text[i + 2] == '"')
        {
            kind = Token::Kind::Text;
            if (!ScanRawText(s, start, i))
            {
                return false;
            }
            Token token{s.m_Text.substr(start, i - start), {start, i}, kind};
            if (!TryDecodeText(s, token, decoded))
            {
                return false;
            }
            out.push_back(std::move(token));
            continue;
        }
        else if (k_C == '"')
        {
            kind = Token::Kind::Text;
            if (!ScanPlainText(s, start, i))
            {
                return false;
            }
            Token token{s.m_Text.substr(start, i - start), {start, i}, kind};
            if (!TryDecodeText(s, token, decoded))
            {
                return false;
            }
            out.push_back(std::move(token));
            continue;
        }
        else if ((k_C == 'c' || k_C == 'w') && i + 1 < n && s.m_Text[i + 1] == '"')
        {
            // R6a.9f (D-C262 / D-C270): `c"..."` / `w"..."` C string literals; plain
            // escapes only, no raw `c"""` form. One Text token whose text keeps the
            // prefix.
            kind = Token::Kind::Text;
            if (i + 3 < k_TextSize && s.m_Text[i + 2] == '"' && s.m_Text[i + 3] == '"')
            {
                FailLex(s, "E0007", "a C string literal has no raw form; write c\"...\" with escapes", {start, i + 4});
                return false;
            }
            if (!ScanPlainText(s, start + 1, i))
            {
                return false;
            }
            Token token{s.m_Text.substr(start, i - start), {start, i}, kind};
            if (!TryDecodeCText(s, token, decoded))
            {
                return false;
            }
            out.push_back(std::move(token));
            continue;
        }
        else if (k_C == 'b' && i + 1 < n && s.m_Text[i + 1] == '"')
        {
            // R6a.9g (D-C280): `b"..."` byte string, a static `Slice<u8>`; no raw
            // form (D-C282).
            kind = Token::Kind::Text;
            if (i + 3 < k_TextSize && s.m_Text[i + 2] == '"' && s.m_Text[i + 3] == '"')
            {
                FailLex(s, "E0007",
                        "a byte string literal has no raw form; write b\"...\" with "
                        "escapes",
                        {start, i + 4});
                return false;
            }
            if (!ScanPlainText(s, start + 1, i))
            {
                return false;
            }
            Token token{s.m_Text.substr(start, i - start), {start, i}, kind};
            if (!TryDecodeByteText(s, token, decoded))
            {
                return false;
            }
            out.push_back(std::move(token));
            continue;
        }
        else if (k_C == '\'' || (k_C == 'b' && i + 1 < k_TextSize && s.m_Text[i + 1] == '\''))
        {
            kind = Token::Kind::Char;
            uint32_t ch = 0;
            if (!TryScanCharLiteral(s, i, ch))
            {
                return false;
            }
        }
        else if (Alpha(k_C))
        {
            kind = Token::Kind::Word;
            while (i < n && (Alpha(s.m_Text[i]) || Digit(s.m_Text[i])))
            {
                ++i;
            }
        }
        else if (Digit(k_C))
        {
            kind = Token::Kind::Number;
            if (k_C == '0' && i + 1 < k_TextSize && (s.m_Text[i + 1] == 'x' || s.m_Text[i + 1] == 'b'))
            {
                while (i < n && (Alpha(s.m_Text[i]) || Digit(s.m_Text[i])))
                {
                    ++i;
                }
            }
            else
            {
                while (i < n && (Digit(s.m_Text[i]) || s.m_Text[i] == '_'))
                {
                    ++i;
                }
                // `0..=9`: a `.` followed by `.` starts a range operator, not a
                // fraction.
                if (i < n && s.m_Text[i] == '.' && (i + 1 >= n || s.m_Text[i + 1] != '.'))
                {
                    kind = Token::Kind::FloatNumber;
                    ++i;
                    while (i < n && (Digit(s.m_Text[i]) || s.m_Text[i] == '_'))
                    {
                        ++i;
                    }
                }
                if (i < n && (s.m_Text[i] == 'e' || s.m_Text[i] == 'E'))
                {
                    kind = Token::Kind::FloatNumber;
                    ++i;
                    if (i < n && (s.m_Text[i] == '+' || s.m_Text[i] == '-'))
                    {
                        ++i;
                    }
                    while (i < n && (Digit(s.m_Text[i]) || s.m_Text[i] == '_'))
                    {
                        ++i;
                    }
                }
                while (i < n && (Alpha(s.m_Text[i]) || Digit(s.m_Text[i])))
                {
                    ++i;
                }
            }
        }
        else
        {
            if (const size_t k_OpLen = MatchMultiCharOperator(s.m_Text, i); k_OpLen > 0)
            {
                i += k_OpLen;
            }
            else
            {
                static constexpr std::string_view k_SingleSymbols = "{}();,:.+-*/%<>=!~&|^?[]@";
                if (k_SingleSymbols.find(k_C) == std::string_view::npos)
                {
                    FailLex(s, k_C == '"' ? "E0901" : "E0100",
                            k_C == '"' ? "text literals are not implemented in this scalar slice"
                                       : "unexpected source character",
                            {i, i + 1});
                    return false;
                }
                ++i;
            }
        }
        const size_t k_Kept = scans && k_C == '$' && kind == Token::Kind::Text
                                  ? (start + 3 < k_TextSize && s.m_Text[start + 1] == '"' &&
                                             s.m_Text[start + 2] == '"' && s.m_Text[start + 3] == '"'
                                         ? 4
                                         : 2)
                                  : i - start;
        out.push_back({s.m_Text.substr(start, k_Kept), {start, i}, kind});
    }
    out.push_back({"<eof>", {i, i}, Token::Kind::End});
    return true;
}

} // namespace SyntaxInternal
auto TryInterpolationHoles(Source& source, size_t start, std::vector<InterpolationHole>& out) -> bool
{
    out.clear();
    InterpolationScans scans;
    size_t end = 0;
    return TryScanInterpolated(source, start, &out, 0, &scans, end);
}
auto InterpolationHoles(Source& source, size_t start) -> std::vector<InterpolationHole>
{
    std::vector<InterpolationHole> holes;
    if (!TryInterpolationHoles(source, start, holes))
    {
        holes.clear();
        SetThreadBail(ThreadBailKind::Stop);
    }
    return holes;
}
auto TryLexInterpolationHole(Source& source, size_t from, size_t to, std::vector<Token>& out) -> bool
{
    InterpolationScans scans;
    return TryLexRange(source, from, to, nullptr, out, &scans);
}
auto LexInterpolationHole(Source& source, size_t from, size_t to) -> std::vector<Token>
{
    std::vector<Token> out;
    if (!TryLexInterpolationHole(source, from, to, out))
    {
        out.clear();
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto TryLex(Source& source, std::vector<Token>& out, std::vector<Trivia>* trivia) -> bool
{
    size_t i = 0;
    if (source.m_Text.starts_with("\xef\xbb\xbf"))
    {
        i = 3;
        if (trivia)
        {
            trivia->push_back({Trivia::Kind::ByteOrderMark, {0, i}});
        }
    }
    return TryLexRange(source, i, source.m_Text.size(), trivia, out);
}
auto Lex(Source& source, std::vector<Trivia>* trivia) -> std::vector<Token>
{
    std::vector<Token> out;
    if (!TryLex(source, out, trivia))
    {
        out.clear();
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto LexSkipping(Source& source, const std::vector<Span>& skips) -> std::optional<std::vector<Token>>
{
    size_t i = source.m_Text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    std::vector<Token> out;
    std::vector<Token> part;
    for (const auto& skip : skips)
    {
        if (skip.m_Start < i || skip.m_End <= skip.m_Start || skip.m_End > source.m_Text.size() ||
            source.m_Text[skip.m_Start] != '{' || source.m_Text[skip.m_End - 1] != '}')
        {
            return std::nullopt;
        }
        if (!TryLexRange(source, i, skip.m_Start, nullptr, part))
        {
            SetThreadBail(ThreadBailKind::Stop);
            return std::nullopt;
        }
        // The End token sits where the scan stopped: past the span start means a
        // comment or a literal ran across it.
        if (part.back().m_Span.m_Start != skip.m_Start)
        {
            return std::nullopt;
        }
        part.pop_back();
        if (out.empty())
        {
            out = std::move(part);
        }
        else
        {
            out.insert(out.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
        }
        out.push_back({std::string(k_LazyBodyText), skip, Token::Kind::Symbol});
        i = skip.m_End;
    }
    std::vector<Token> rest;
    if (!TryLexRange(source, i, source.m_Text.size(), nullptr, rest))
    {
        SetThreadBail(ThreadBailKind::Stop);
        return std::nullopt;
    }
    out.insert(out.end(), std::make_move_iterator(rest.begin()), std::make_move_iterator(rest.end()));
    return out;
}

} // namespace Agni
