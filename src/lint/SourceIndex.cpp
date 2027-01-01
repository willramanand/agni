#include "lint/SourceIndex.hpp"

#include <algorithm>
#include <cctype>
#include <optional>

#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni
{
namespace
{

auto TrySkipComment(std::string_view text, size_t& pos, size_t limit) -> bool
{
    if (pos + 1 >= limit || text[pos] != '/')
    {
        return false;
    }
    if (text[pos + 1] == '/')
    {
        pos += 2;
        while (pos < limit && text[pos] != '\n')
        {
            ++pos;
        }
        return true;
    }
    if (text[pos + 1] == '*')
    {
        pos += 2;
        while (pos + 1 < limit && (text[pos] != '*' || text[pos + 1] != '/'))
        {
            ++pos;
        }
        pos = (pos + 1 < limit) ? pos + 2 : limit;
        return true;
    }
    return false;
}

auto SkipQuotedLiteral(std::string_view text, size_t pos, char quote, size_t limit) -> size_t
{
    ++pos;
    while (pos < limit)
    {
        if (text[pos] == '\\' && pos + 1 < limit)
        {
            pos += 2;
            continue;
        }
        if (text[pos] == quote)
        {
            return pos + 1;
        }
        ++pos;
    }
    return limit;
}

auto SkipRawFrom(std::string_view text, size_t from, size_t quotes, size_t limit) -> size_t
{
    size_t pos = from;
    while (pos < limit)
    {
        if (text[pos] != '"')
        {
            ++pos;
            continue;
        }
        size_t run = 0;
        while (pos < limit && text[pos] == '"')
        {
            ++pos;
            ++run;
        }
        if (run == quotes)
        {
            return pos;
        }
    }
    return limit;
}

auto SkipStringLiteral(std::string_view text, size_t opener, size_t limit) -> size_t
{
    size_t quotes = 0;
    while (opener + quotes < limit && text[opener + quotes] == '"')
    {
        ++quotes;
    }
    if (quotes == 2)
    {
        return opener + 2;
    }
    if (quotes >= 3)
    {
        return SkipRawFrom(text, opener + quotes, quotes, limit);
    }
    return SkipQuotedLiteral(text, opener, '"', limit);
}

constexpr size_t k_MaxInterpDepth = 64;

auto FindWordInRange(std::string_view text, size_t start, size_t limit, std::string_view needle, size_t depth)
    -> std::optional<Span>;

auto SkipInterpolatedHole(std::string_view text, size_t openBrace, size_t limit, size_t depth, size_t& splitOut,
                          size_t& closeOut) -> bool
{
    splitOut = std::string_view::npos;
    size_t pos = openBrace + 1;
    size_t braceDepth = 0;
    while (pos < limit)
    {
        if (TrySkipComment(text, pos, limit))
        {
            continue;
        }
        const char k_C = text[pos];
        if (k_C == '$' && pos + 1 < limit && text[pos + 1] == '"')
        {
            if (depth >= k_MaxInterpDepth)
            {
                return false;
            }
            size_t nestedQuotes = 0;
            size_t nested = pos + 1;
            while (nested < limit && text[nested] == '"')
            {
                ++nested;
                ++nestedQuotes;
            }
            if (nestedQuotes == 2)
            {
                pos = nested;
                continue;
            }
            const bool k_NestedRaw = nestedQuotes >= 3;
            while (nested < limit)
            {
                const char k_Ch = text[nested];
                if (k_Ch == '"')
                {
                    if (!k_NestedRaw)
                    {
                        ++nested;
                        break;
                    }
                    size_t run = 0;
                    while (nested < limit && text[nested] == '"')
                    {
                        ++nested;
                        ++run;
                    }
                    if (run == nestedQuotes)
                    {
                        break;
                    }
                }
                else if ((!k_NestedRaw && k_Ch == '\\' && nested + 1 < limit) ||
                         ((k_Ch == '{' || k_Ch == '}') && nested + 1 < limit && text[nested + 1] == k_Ch))
                {
                    nested += 2;
                }
                else if (k_Ch == '{')
                {
                    size_t innerSplit = 0;
                    size_t innerClose = 0;
                    if (!SkipInterpolatedHole(text, nested, limit, depth + 1, innerSplit, innerClose))
                    {
                        return false;
                    }
                    nested = innerClose + 1;
                }
                else
                {
                    ++nested;
                }
            }
            pos = nested;
            continue;
        }
        if (k_C == '"')
        {
            pos = SkipStringLiteral(text, pos, limit);
            continue;
        }
        if (k_C == '\'')
        {
            pos = SkipQuotedLiteral(text, pos, '\'', limit);
            continue;
        }
        if (k_C == '(' || k_C == '[' || k_C == '{')
        {
            ++braceDepth;
            ++pos;
            continue;
        }
        if ((k_C == ')' || k_C == ']') && braceDepth > 0)
        {
            --braceDepth;
            ++pos;
            continue;
        }
        if (k_C == '}')
        {
            if (braceDepth == 0)
            {
                closeOut = pos;
                if (splitOut == std::string_view::npos)
                {
                    splitOut = pos;
                }
                return true;
            }
            --braceDepth;
            ++pos;
            continue;
        }
        if (k_C == ':' && pos + 1 < limit && text[pos + 1] == ':')
        {
            pos += 2;
            continue;
        }
        if (braceDepth == 0 && k_C == ':')
        {
            if (splitOut == std::string_view::npos)
            {
                splitOut = pos;
            }
            while (pos < limit && text[pos] != '}' && text[pos] != '\n' && text[pos] != '"')
            {
                ++pos;
            }
            if (pos < limit && text[pos] == '}')
            {
                continue;
            }
            return false;
        }
        if (braceDepth == 0 && k_C == ',' && splitOut == std::string_view::npos)
        {
            splitOut = pos;
        }
        ++pos;
    }
    return false;
}

auto ScanInterpolatedForWord(std::string_view text, size_t start, size_t limit, std::string_view needle, size_t depth,
                             std::optional<Span>& matchOut) -> size_t
{
    size_t pos = start + 1;
    size_t quotes = 0;
    while (pos < limit && text[pos] == '"')
    {
        ++pos;
        ++quotes;
    }
    if (quotes == 2)
    {
        return pos;
    }
    const bool k_Raw = quotes >= 3;
    while (pos < limit)
    {
        const char k_C = text[pos];
        if (k_C == '"')
        {
            if (!k_Raw)
            {
                return pos + 1;
            }
            size_t run = 0;
            while (pos < limit && text[pos] == '"')
            {
                ++pos;
                ++run;
            }
            if (run == quotes)
            {
                return pos;
            }
        }
        else if ((!k_Raw && k_C == '\\' && pos + 1 < limit) ||
                 ((k_C == '{' || k_C == '}') && pos + 1 < limit && text[pos + 1] == k_C))
        {
            pos += 2;
        }
        else if (k_C == '{')
        {
            size_t split = 0;
            size_t close = 0;
            if (depth >= k_MaxInterpDepth || !SkipInterpolatedHole(text, pos, limit, depth + 1, split, close))
            {
                return limit;
            }
            if (!matchOut)
            {
                matchOut = FindWordInRange(text, pos + 1, split, needle, depth + 1);
            }
            pos = close + 1;
        }
        else
        {
            ++pos;
        }
    }
    return limit;
}

auto FindWordInRange(std::string_view text, size_t start, size_t limit, std::string_view needle, size_t depth)
    -> std::optional<Span>
{
    size_t i = start;
    while (i < limit)
    {
        if (TrySkipComment(text, i, limit))
        {
            continue;
        }
        if (text[i] == '$' && i + 1 < limit && text[i + 1] == '"')
        {
            std::optional<Span> holeMatch;
            i = ScanInterpolatedForWord(text, i, limit, needle, depth, holeMatch);
            if (holeMatch)
            {
                return holeMatch;
            }
            continue;
        }
        if (text[i] == '"')
        {
            i = SkipStringLiteral(text, i, limit);
            continue;
        }
        if (text[i] == '\'')
        {
            i = SkipQuotedLiteral(text, i, text[i], limit);
            continue;
        }
        if (WordByte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0)
        {
            const size_t k_Start = i;
            while (i < limit && WordByte(text[i]))
            {
                ++i;
            }
            if (text.substr(k_Start, i - k_Start) == needle)
            {
                return Span{k_Start, i};
            }
            continue;
        }
        ++i;
    }
    return std::nullopt;
}

// Reuse the parser's bounded interpolation scanner. Literal text and format
// specifiers cannot reference an item, but expressions inside holes can.
auto IndexInterpolation(Source& source, SourceIndex& index, size_t start) -> size_t
{
    const auto k_Holes = InterpolationHoles(source, start);
    for (const auto& hole : k_Holes)
    {
        for (const auto& token : LexInterpolationHole(source, hole.m_Open + 1, hole.m_Split))
        {
            if (token.m_Kind == Token::Kind::Word)
            {
                index.m_CodeWords[TextOf(source, token.m_Span)].push_back(token.m_Span);
            }
            else if (token.m_Kind == Token::Kind::Text && token.m_Text.starts_with('$'))
            {
                IndexInterpolation(source, index, token.m_Span.m_Start);
            }
        }
    }
    return k_Holes.empty() ? start + 2 : k_Holes.back().m_Close + 1;
}

auto OnlyWsOrStatementDelim(std::string_view slice) -> bool
{
    for (const char k_C : slice)
    {
        if (k_C != ' ' && k_C != '\t' && k_C != '\r' && k_C != ';' && k_C != ',' && k_C != ')' && k_C != '}')
        {
            return false;
        }
    }
    return true;
}

auto ContainsWordPrefix(std::string_view lowerText, std::string_view needle) -> bool
{
    if (needle.empty())
    {
        return false;
    }
    size_t pos = 0;
    while ((pos = lowerText.find(needle, pos)) != std::string_view::npos)
    {
        if (pos == 0 || !WordByte(lowerText[pos - 1]))
        {
            return true;
        }
        ++pos;
    }
    return false;
}

} // namespace

auto WordByte(char c) -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

auto LowerAscii(char c) -> char
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

auto ToLowerAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        out.push_back(LowerAscii(k_C));
    }
    return out;
}

auto TextOf(const Source& source, Span span) -> std::string_view
{
    if (span.m_End > source.m_Text.size() || span.m_Start >= span.m_End)
    {
        return {};
    }
    return std::string_view{source.m_Text}.substr(span.m_Start, span.m_End - span.m_Start);
}

void ScanSource(Source& source, SourceIndex& index)
{
    const std::string_view k_Text = source.m_Text;
    const size_t k_N = k_Text.size();
    size_t i = 0;
    while (i < k_N)
    {
        const size_t k_CommentStart = i;
        if (TrySkipComment(k_Text, i, k_N))
        {
            index.m_Comments.push_back({k_CommentStart, i});
            continue;
        }
        // Raw strings may contain entire comment lines. For interpolations, start
        // the closing-quote search after the last hole, whose expression can itself
        // quote text.
        if (k_Text[i] == '"' || k_Text.substr(i, 2) == "$\"")
        {
            const size_t k_Opener = i + (k_Text[i] == '$' ? 1u : 0u);
            const size_t k_After = k_Opener == i ? k_Opener + 1 : IndexInterpolation(source, index, i);
            size_t quotes = 0;
            while (k_Opener + quotes < k_N && k_Text[k_Opener + quotes] == '"')
            {
                ++quotes;
            }
            if (quotes == 2)
            {
                i = k_Opener + 2;
            }
            else if (quotes >= 3)
            {
                i = SkipRawFrom(k_Text, std::max(k_After, k_Opener + quotes), quotes, k_N);
            }
            else
            {
                i = SkipQuotedLiteral(k_Text, k_After - 1, '"', k_N);
            }
            continue;
        }
        if (k_Text[i] == '\'')
        {
            i = SkipQuotedLiteral(k_Text, i, k_Text[i], k_N);
            continue;
        }
        if (WordByte(k_Text[i]) && std::isdigit(static_cast<unsigned char>(k_Text[i])) == 0)
        {
            const size_t k_Start = i;
            while (i < k_N && WordByte(k_Text[i]))
            {
                ++i;
            }
            index.m_CodeWords[k_Text.substr(k_Start, i - k_Start)].push_back({k_Start, i});
            continue;
        }
        ++i;
    }
}

auto LineStartOf(std::string_view text, size_t offset) -> size_t
{
    if (offset > text.size())
    {
        offset = text.size();
    }
    if (offset == 0)
    {
        return 0;
    }
    const size_t k_Nl = text.rfind('\n', offset - 1);
    return k_Nl == std::string_view::npos ? 0 : k_Nl + 1;
}

auto LineEndOf(std::string_view text, size_t offset) -> size_t
{
    if (offset >= text.size())
    {
        return text.size();
    }
    const size_t k_Nl = text.find('\n', offset);
    return k_Nl == std::string_view::npos ? text.size() : k_Nl;
}

auto LineIsBlank(std::string_view line) -> bool
{
    for (const char k_C : line)
    {
        if (k_C != ' ' && k_C != '\t' && k_C != '\r')
        {
            return false;
        }
    }
    return true;
}

auto StripSpace(std::string_view text) -> std::string_view
{
    const size_t k_Begin = text.find_first_not_of(" \t\r");
    if (k_Begin == std::string_view::npos)
    {
        return {};
    }
    return text.substr(k_Begin, text.find_last_not_of(" \t\r") - k_Begin + 1);
}

void CollectCommentsOverlapping(const SourceIndex& index, Span range, std::vector<Span>& out)
{
    if (range.m_Start >= range.m_End)
    {
        return;
    }
    for (const auto& c : index.m_Comments)
    {
        if (c.m_End <= range.m_Start)
        {
            continue;
        }
        if (c.m_Start >= range.m_End)
        {
            break;
        }
        out.push_back(c);
    }
}

auto IsLintDirective(std::string_view comment) -> bool
{
    return comment.starts_with("//") && StripSpace(comment.substr(2)).starts_with("agni:allow");
}

auto CommentAllows(std::string_view rawComment, std::string_view lowerCode, std::string_view ruleName,
                   std::initializer_list<std::string_view> extraKeywords) -> bool
{
    const std::string k_Lower = ToLowerAscii(rawComment);
    const std::string k_AllowCode = "allow(" + std::string(lowerCode) + ")";
    const std::string k_AllowRule = "allow(" + std::string(ruleName) + ")";
    if (k_Lower.find(k_AllowCode) != std::string::npos || k_Lower.find(k_AllowRule) != std::string::npos ||
        k_Lower.find("allow(all)") != std::string::npos || ContainsWordPrefix(k_Lower, "nolint") ||
        k_Lower.find("lint:ignore") != std::string::npos || k_Lower.find("agni:allow") != std::string::npos)
    {
        return true;
    }
    static constexpr std::string_view k_GeneralMarkers[] = {
        "intentional", "deliberate", "by design", "on purpose", "expected",
    };
    for (const auto k_Marker : k_GeneralMarkers)
    {
        if (ContainsWordPrefix(k_Lower, k_Marker))
        {
            return true;
        }
    }
    for (const auto k_Kw : extraKeywords)
    {
        const unsigned char k_Head = k_Kw.empty() ? 0U : static_cast<unsigned char>(k_Kw.front());
        const bool k_AlphaNum = (k_Head >= 'a' && k_Head <= 'z') || (k_Head >= 'A' && k_Head <= 'Z') ||
                                (k_Head >= '0' && k_Head <= '9') || k_Head == '_';
        if (!k_Kw.empty() && !k_AlphaNum)
        {
            if (k_Lower.find(k_Kw) != std::string::npos)
            {
                return true;
            }
        }
        else if (ContainsWordPrefix(k_Lower, k_Kw))
        {
            return true;
        }
    }
    return false;
}

auto HasIntentionalComment(const Source& source, const SourceIndex& index, Span target, std::string_view code,
                           std::string_view ruleName, std::initializer_list<std::string_view> extraKeywords,
                           Span docSpan, CommentScope scope) -> bool
{
    const bool k_OuterOnly = scope == CommentScope::Outer;
    const bool k_ArmOnly = scope == CommentScope::Arm;
    const std::string_view k_Text = source.m_Text;
    const std::string k_LowerCode = ToLowerAscii(code);
    if (docSpan.m_End <= k_Text.size() && docSpan.m_Start < docSpan.m_End)
    {
        if (CommentAllows(k_Text.substr(docSpan.m_Start, docSpan.m_End - docSpan.m_Start), k_LowerCode, ruleName,
                          extraKeywords))
        {
            return true;
        }
    }
    if (target.m_Start >= target.m_End || target.m_End > k_Text.size())
    {
        return false;
    }

    std::vector<Span> candidateComments;
    const size_t k_Ls = LineStartOf(k_Text, target.m_Start);
    const size_t k_FirstLe = LineEndOf(k_Text, target.m_Start);
    const size_t k_EndLe = LineEndOf(k_Text, target.m_End);

    // 1. Same-line leading comments (`/* unused */ x: i32`) and comments inside
    // `target`.
    CollectCommentsOverlapping(index, {k_ArmOnly ? target.m_Start : k_Ls, k_OuterOnly ? target.m_Start : target.m_End},
                               candidateComments);
    // 2. Trailing comment on the first line of `target` (e.g. multi-line `fn
    // unused() { // keep`).
    if (!k_OuterOnly && !k_ArmOnly)
    {
        CollectCommentsOverlapping(index, {target.m_Start, k_FirstLe}, candidateComments);
    }
    // 3. Trailing comment after `target.end` on its ending line (`let x = 1; //
    // keep`).
    for (const auto& c : index.m_Comments)
    {
        if (c.m_Start < target.m_End)
        {
            continue;
        }
        if (c.m_Start > k_EndLe)
        {
            break;
        }
        if (OnlyWsOrStatementDelim(k_Text.substr(target.m_End, c.m_Start - target.m_End)))
        {
            candidateComments.push_back(c);
        }
    }

    // 4. Contiguous comment lines (or `@attr` lines directly beneath comments)
    // above `target.start`.
    size_t cursor = k_ArmOnly && !LineIsBlank(k_Text.substr(k_Ls, target.m_Start - k_Ls)) ? 0 : k_Ls;
    while (cursor > 0)
    {
        const size_t k_PrevEnd = cursor - 1;
        const size_t k_PrevStart = LineStartOf(k_Text, k_PrevEnd);
        const std::string_view k_Line = k_Text.substr(k_PrevStart, k_PrevEnd - k_PrevStart);
        if (LineIsBlank(k_Line))
        {
            break;
        }
        size_t nonWs = 0;
        while (nonWs < k_Line.size() && (k_Line[nonWs] == ' ' || k_Line[nonWs] == '\t'))
        {
            ++nonWs;
        }
        if (nonWs < k_Line.size() && k_Line[nonWs] == '@')
        {
            cursor = k_PrevStart;
            continue;
        }
        std::vector<Span> onLine;
        CollectCommentsOverlapping(index, {k_PrevStart, k_PrevEnd}, onLine);
        if (onLine.empty())
        {
            break;
        }
        // Only treat the line as a pure comment line when nothing precedes the
        // first comment except ws.
        bool codeBeforeComment = false;
        const size_t k_FirstC = onLine.front().m_Start;
        if (k_FirstC > k_PrevStart)
        {
            codeBeforeComment = !LineIsBlank(k_Text.substr(k_PrevStart, k_FirstC - k_PrevStart));
        }
        if (codeBeforeComment)
        {
            break;
        }
        candidateComments.insert(candidateComments.end(), onLine.begin(), onLine.end());
        cursor = k_PrevStart;
    }

    for (const auto& c : candidateComments)
    {
        if (c.m_End <= k_Text.size() && c.m_Start < c.m_End &&
            !(index.m_Structured && IsLintDirective(TextOf(source, c))) &&
            CommentAllows(k_Text.substr(c.m_Start, c.m_End - c.m_Start), k_LowerCode, ruleName, extraKeywords))
        {
            return true;
        }
    }
    return false;
}

auto FindIdentSpan(const Source& source, Span range, std::string_view name) -> Span
{
    if (name.empty() || range.m_End > source.m_Text.size() || range.m_Start >= range.m_End)
    {
        return range;
    }
    return FindWordInRange(source.m_Text, range.m_Start, range.m_End, name, 0).value_or(range);
}

auto FindDeclNameSpan(const Source& source, Span range, std::string_view declName, std::string_view kw) -> Span
{
    std::string_view shortName = declName;
    if (const size_t k_Dot = declName.rfind('.'); k_Dot != std::string_view::npos)
    {
        shortName = declName.substr(k_Dot + 1);
    }
    Span search = range;
    if (!kw.empty() && range.m_End <= source.m_Text.size() && range.m_Start < range.m_End)
    {
        const Span k_KwSpan = FindIdentSpan(source, range, kw);
        if (k_KwSpan.m_End < range.m_End && k_KwSpan.m_End - k_KwSpan.m_Start == kw.size())
        {
            search.m_Start = k_KwSpan.m_End;
        }
    }
    // For methods `fn [q::]Type<T>.name`, advance past `.` if one appears before
    // `(`.
    if (declName.find('.') != std::string_view::npos && search.m_End <= source.m_Text.size())
    {
        const std::string_view k_Slice = source.m_Text;
        for (size_t i = search.m_Start; i < search.m_End && k_Slice[i] != '(' && k_Slice[i] != '{'; ++i)
        {
            if (k_Slice[i] == '.')
            {
                search.m_Start = i + 1;
                break;
            }
        }
    }
    return FindIdentSpan(source, search, shortName);
}

auto ContainsAsKeyword(std::string_view text) -> bool
{
    return FindWordInRange(text, 0, text.size(), "as", 0).has_value();
}

} // namespace Agni
