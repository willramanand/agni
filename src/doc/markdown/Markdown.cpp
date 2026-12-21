#include "doc/markdown/Markdown.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "Utf8.h"

// A line-for-line port of scripts/build_manual.py's Converter: each function
// names the Python method it mirrors, and regexes are spelled out as scans with
// the same match rules (Python `\s` / `\w`; a non-ASCII byte counts as a word
// character, D322).
namespace Agni::Doc
{
namespace
{

struct Failure
{
    std::size_t m_Line = 0;
    std::string m_Message;
};

template <typename Value>
using RenderResult = std::expected<Value, Failure>;

[[nodiscard]]
auto Fail(std::size_t line, std::string message) noexcept -> std::unexpected<Failure>
{
    return std::unexpected(Failure{line, std::move(message)});
}

[[nodiscard]]
auto IsSpace(char ch) noexcept -> bool
{
    const auto k_Byte = static_cast<unsigned char>(ch);
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f' ||
           (k_Byte >= 0x1cU && k_Byte <= 0x1fU);
}

[[nodiscard]]
auto IsWord(char ch) noexcept -> bool
{
    const auto k_Byte = static_cast<unsigned char>(ch);
    return k_Byte >= 0x80U || std::isalnum(k_Byte) != 0 || ch == '_';
}

[[nodiscard]]
auto IsDigit(char ch) noexcept -> bool
{
    return ch >= '0' && ch <= '9';
}

[[nodiscard]]
auto Lstrip(std::string_view text) noexcept -> std::string_view
{
    while (!text.empty() && IsSpace(text.front()))
    {
        text.remove_prefix(1);
    }
    return text;
}

[[nodiscard]]
auto Strip(std::string_view text) noexcept -> std::string_view
{
    text = Lstrip(text);
    while (!text.empty() && IsSpace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]]
auto SplitWords(std::string_view text) noexcept -> std::vector<std::string_view>
{
    std::vector<std::string_view> words;
    std::size_t at = 0;
    while (at < text.size())
    {
        while (at < text.size() && IsSpace(text[at]))
        {
            ++at;
        }
        std::size_t end = at;
        while (end < text.size() && !IsSpace(text[end]))
        {
            ++end;
        }
        if (end > at)
        {
            words.push_back(text.substr(at, end - at));
        }
        at = end;
    }
    return words;
}

// html.escape(text, quote)
[[nodiscard]]
auto Escape(std::string_view text, bool quote) noexcept -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Char : text)
    {
        switch (k_Char)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += quote ? "&quot;" : "\"";
            break;
        case '\'':
            out += quote ? "&#x27;" : "'";
            break;
        default:
            out += k_Char;
            break;
        }
    }
    return out;
}

// Code point ranges (>= 0x80) Python's str.isprintable() rejects, sorted
// (D349).
constexpr std::array<std::uint32_t, 2> k_Nonprintable[] = {
#include "doc/markdown/NonPrintable.inc"
};

// Python repr() of a plain string, for error messages.
[[nodiscard]]
auto Repr(std::string_view text) noexcept -> std::string
{
    const char k_Quote =
        text.find('\'') != std::string_view::npos && text.find('"') == std::string_view::npos ? '"' : '\'';
    static constexpr std::string_view k_Hex = "0123456789abcdef";
    std::string out(1, k_Quote);
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        const char k_Char = text[index];
        const auto k_Byte = static_cast<unsigned char>(k_Char);
        if (k_Byte >= 0x80U)
        {
            // D349: a code point Python's isprintable() rejects escapes as `\xhh` /
            // `\uhhhh` / `\Uhhhhhhhh`; printable ones (and invalid bytes) pass through.
            std::array<unsigned char, 4> utf8Bytes{};
            const std::size_t k_Available = std::min<std::size_t>(utf8Bytes.size(), text.size() - index);
            for (std::size_t offset = 0; offset < k_Available; ++offset)
            {
                utf8Bytes[offset] = static_cast<unsigned char>(text[index + offset]);
            }
            const auto k_Scalar = agni_utf8_decode(utf8Bytes.data(), k_Available);
            if (k_Scalar.width == 0)
            {
                out += k_Char;
                continue;
            }
            const std::uint32_t k_CodePoint = k_Scalar.value;
            const auto* const k_Range =
                std::upper_bound(std::begin(k_Nonprintable), std::end(k_Nonprintable), k_CodePoint,
                                 [](std::uint32_t value, const std::array<std::uint32_t, 2>& range) noexcept
                                 {
                                     return value < range[0];
                                 });
            if (k_Range != std::begin(k_Nonprintable) && k_CodePoint <= (*std::prev(k_Range))[1])
            {
                const int k_Digits = k_CodePoint < 0x100U ? 2 : k_CodePoint < 0x10000U ? 4 : 8;
                out += k_Digits == 2 ? "\\x" : k_Digits == 4 ? "\\u" : "\\U";
                for (int shift = (k_Digits - 1) * 4; shift >= 0; shift -= 4)
                {
                    out += k_Hex[static_cast<std::size_t>((k_CodePoint >> static_cast<unsigned>(shift)) & 15U)];
                }
            }
            else
            {
                out.append(text.substr(index, k_Scalar.width));
            }
            index += k_Scalar.width - 1;
            continue;
        }
        if (k_Char == '\\' || k_Char == k_Quote)
        {
            out += '\\';
            out += k_Char;
        }
        else if (k_Char == '\t')
        {
            out += "\\t";
        }
        else if (k_Char == '\n')
        {
            out += "\\n";
        }
        else if (k_Char == '\r')
        {
            out += "\\r";
        }
        else if (k_Byte < 0x20U || k_Byte == 0x7fU)
        {
            out += "\\x";
            out += k_Hex[static_cast<std::size_t>(k_Byte >> 4U)];
            out += k_Hex[static_cast<std::size_t>(k_Byte & 15U)];
        }
        else
        {
            out += k_Char;
        }
    }
    return out + k_Quote;
}

[[nodiscard]]
auto WithoutMarks(std::string_view text) noexcept -> std::string
{
    std::string out;
    for (const char k_Char : text)
    {
        if (k_Char != '`' && k_Char != '*')
        {
            out += k_Char;
        }
    }
    return out;
}

// Keep heading IDs in sync with build_manual.py and diagnostic chapter links.
[[nodiscard]]
auto Slug(std::string_view text) noexcept -> std::string
{
    std::string out;
    std::size_t spaces = 0;
    for (const char k_Char : text)
    {
        if (k_Char == ' ' && !out.empty())
        {
            ++spaces;
        }
        else if ((k_Char >= 'a' && k_Char <= 'z') || (k_Char >= 'A' && k_Char <= 'Z') || IsDigit(k_Char) ||
                 k_Char == '_' || k_Char == '-')
        {
            out.append(spaces, '-');
            spaces = 0;
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(k_Char)));
        }
    }
    return out.empty() ? "section" : out;
}

[[nodiscard]]
auto HtmlName(std::string_view mdName) noexcept -> std::string
{
    return mdName == "README.md" ? "index.html" : std::string(mdName.substr(0, mdName.size() - 3)) + ".html";
}

[[nodiscard]]
auto HasRawHtml(std::string_view text) noexcept -> bool
{
    static constexpr std::array<std::string_view, 36> k_Tags = {
        "a",    "abbr",   "b",     "blockquote", "br",      "code", "details", "div", "em", "h1", "h2",  "h3",
        "h4",   "h5",     "h6",    "hr",         "i",       "img",  "kbd",     "li",  "ol", "p",  "pre", "script",
        "span", "strong", "style", "sub",        "summary", "sup",  "table",   "td",  "th", "tr", "u",   "ul"};
    for (std::size_t at = text.find('<'); at != std::string_view::npos; at = text.find('<', at + 1))
    {
        if (text.substr(at, 4) == "<!--")
        {
            return true;
        }
        const std::size_t k_Name = at + 1 + static_cast<std::size_t>(at + 1 < text.size() && text[at + 1] == '/');
        for (const auto k_Tag : k_Tags)
        {
            if (k_Name + k_Tag.size() >= text.size())
            {
                continue;
            }
            bool isSame = true;
            for (std::size_t index = 0; index < k_Tag.size(); ++index)
            {
                isSame = isSame && std::tolower(static_cast<unsigned char>(text[k_Name + index])) == k_Tag[index];
            }
            const char k_Next = text[k_Name + k_Tag.size()];
            if (isSame && (IsSpace(k_Next) || k_Next == '/' || k_Next == '>'))
            {
                return true;
            }
        }
    }
    return false;
}

// Converter.emphasis: `\*\*(?!\s)(.+?)(?<!\s)\*\*` -> strong, then
// `(?<![\w*])\*(?![\s*])(.+?)(?<![\s*])\*(?![\w*])` -> em.
// A closer test never looks at the opener, so once a scan from `index` finds none,
// no later opener can close either: `hasNoStrong` / `hasNoEm` stop the rescans that
// made `*a *a *a ...` quadratic.
[[nodiscard]]
auto Emphasis(std::string_view text) noexcept -> std::string
{
    std::string strong;
    bool hasNoStrong = false;
    bool hasNoEm = false;
    for (std::size_t index = 0; index < text.size();)
    {
        if (!hasNoStrong && text.substr(index, 2) == "**" && index + 2 < text.size() && !IsSpace(text[index + 2]))
        {
            std::size_t closeIndex = index + 3;
            while (closeIndex + 1 < text.size() &&
                   (text[closeIndex] != '*' || text[closeIndex + 1] != '*' || IsSpace(text[closeIndex - 1])))
            {
                ++closeIndex;
            }
            if (closeIndex + 1 < text.size())
            {
                strong += "<strong>";
                strong += text.substr(index + 2, closeIndex - index - 2);
                strong += "</strong>";
                index = closeIndex + 2;
                continue;
            }
            hasNoStrong = true;
        }
        strong += text[index++];
    }
    const std::string_view k_StrongView = strong;
    const auto k_Closes = [&](std::size_t closeIndex) noexcept
    {
        return k_StrongView[closeIndex] == '*' && !IsSpace(k_StrongView[closeIndex - 1]) &&
               k_StrongView[closeIndex - 1] != '*' &&
               (closeIndex + 1 == k_StrongView.size() ||
                (!IsWord(k_StrongView[closeIndex + 1]) && k_StrongView[closeIndex + 1] != '*'));
    };
    std::string out;
    for (std::size_t index = 0; index < k_StrongView.size();)
    {
        if (!hasNoEm && k_StrongView[index] == '*' &&
            (index == 0 || (!IsWord(k_StrongView[index - 1]) && k_StrongView[index - 1] != '*')) &&
            index + 1 < k_StrongView.size() && !IsSpace(k_StrongView[index + 1]) && k_StrongView[index + 1] != '*')
        {
            std::size_t closeIndex = index + 2;
            while (closeIndex < k_StrongView.size() && !k_Closes(closeIndex))
            {
                ++closeIndex;
            }
            if (closeIndex < k_StrongView.size())
            {
                out += "<em>";
                out += k_StrongView.substr(index + 1, closeIndex - index - 1);
                out += "</em>";
                index = closeIndex + 1;
                continue;
            }
            hasNoEm = true;
        }
        out += k_StrongView[index++];
    }
    return out;
}

// Replaces `\0<n>\0` placeholders with held[n].
[[nodiscard]]
auto Unhold(std::string_view text, const std::vector<std::string>& held) noexcept -> std::string
{
    std::string out;
    for (std::size_t index = 0; index < text.size();)
    {
        if (text[index] == '\0')
        {
            const std::size_t k_End = text.find('\0', index + 1);
            if (k_End == std::string_view::npos)
            {
                break;
            }
            const std::string_view k_Digits = text.substr(index + 1, k_End - index - 1);
            std::size_t heldIndex = 0;
            const auto [k_Ptr, k_Error] =
                std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), heldIndex);
            if (k_Error == std::errc{} && k_Ptr == k_Digits.data() + k_Digits.size() && heldIndex < held.size())
            {
                out += held[heldIndex];
            }
            index = k_End + 1;
        }
        else
        {
            out += text[index++];
        }
    }
    return out;
}

[[nodiscard]]
auto Hold(std::vector<std::string>& held, std::string html) noexcept -> std::string
{
    held.push_back(std::move(html));
    return '\0' + std::to_string(held.size() - 1) + '\0';
}

struct LinkMatch
{
    std::string_view m_Label;
    std::string_view m_Target;
    std::size_t m_End = 0;
};

// The two forward scans of LINK_RE, answered without rescanning (a `[` run with
// no closing `]`, or `[a](bbbb[a](bbbb...` without a `)`, rescanned to the end
// of the text per `[`: quadratic). Memory is one index per `]` and per backtick,
// never a table per input byte. `Close(i)` = where a label scan starting at `i`
// ends (first `]` outside a backtick pair; `npos` = none or an unpaired
// backtick): the nearest `]` or backtick at or after `i`, and a backtick answers
// with the memoized result of the scan from the next backtick on (`m_TickClose`).
// `Stop(i)` = first `)` or space at or after `i`: a binary search over their
// indexes, right for queries in any order (MatchLink asks at `Close(pos + 1) + 2`,
// which can be smaller for a later `[` whose label scan ends inside an earlier
// one's backtick pair).
class LinkScan
{
public:
    explicit LinkScan(std::string_view text) noexcept
    {
        for (std::size_t index = 0; index < text.size(); ++index)
        {
            if (text[index] == ']')
            {
                m_Closers.push_back(index);
            }
            else if (text[index] == '`')
            {
                m_Ticks.push_back(index);
            }
            if (text[index] == ')' || IsSpace(text[index]))
            {
                m_Stops.push_back(index);
            }
        }
        m_TickClose.assign(m_Ticks.size(), std::string_view::npos);
        for (std::size_t tickIndex = m_Ticks.size(); tickIndex-- > 0;)
        {
            m_TickClose[tickIndex] =
                tickIndex + 1 < m_Ticks.size() ? Close(m_Ticks[tickIndex + 1] + 1) : std::string_view::npos;
        }
    }

    [[nodiscard]]
    auto Close(std::size_t from) const noexcept -> std::size_t
    {
        const auto k_Closer = std::lower_bound(m_Closers.begin(), m_Closers.end(), from);
        const auto k_Tick = std::lower_bound(m_Ticks.begin(), m_Ticks.end(), from);
        const std::size_t k_CloserAt = k_Closer == m_Closers.end() ? std::string_view::npos : *k_Closer;
        const std::size_t k_TickAt = k_Tick == m_Ticks.end() ? std::string_view::npos : *k_Tick;
        if (k_CloserAt < k_TickAt)
        {
            return k_CloserAt;
        }
        if (k_TickAt == std::string_view::npos)
        {
            return std::string_view::npos; // both npos: no `]` and no backtick left
        }
        return m_TickClose[static_cast<std::size_t>(k_Tick - m_Ticks.begin())];
    }

    [[nodiscard]]
    auto Stop(std::size_t from) const noexcept -> std::size_t
    {
        const auto k_Found = std::lower_bound(m_Stops.begin(), m_Stops.end(), from);
        return k_Found == m_Stops.end() ? std::string_view::npos : *k_Found;
    }

private:
    std::vector<std::size_t> m_Closers;
    std::vector<std::size_t> m_Ticks;
    std::vector<std::size_t> m_TickClose;
    std::vector<std::size_t> m_Stops;
};

// LINK_RE `\[((?:[^\]`]|`[^`]*`)+)\]\(([^)\s]+)\)` anchored at `pos`.
[[nodiscard]]
auto MatchLink(std::string_view text, std::size_t pos, const LinkScan& scan) noexcept -> std::optional<LinkMatch>
{
    const std::size_t k_At = scan.Close(pos + 1);
    if (k_At == std::string_view::npos || k_At == pos + 1 || k_At + 1 >= text.size() || text[k_At + 1] != '(')
    {
        return std::nullopt;
    }
    const std::size_t k_Target = k_At + 2;
    const std::size_t k_Stop = scan.Stop(k_Target);
    if (k_Stop == k_Target || k_Stop >= text.size() || text[k_Stop] != ')')
    {
        return std::nullopt;
    }
    return LinkMatch{text.substr(pos + 1, k_At - pos - 1), text.substr(k_Target, k_Stop - k_Target), k_Stop + 1};
}

struct Marker
{
    std::size_t m_Indent = 0;
    bool m_IsOrdered = false;
    std::string_view m_Rest;
};

// `^(\s*)([-*]|\d+\.)\s+(.*)$`
[[nodiscard]]
auto MatchMarker(std::string_view line) noexcept -> std::optional<Marker>
{
    std::size_t at = 0;
    while (at < line.size() && IsSpace(line[at]))
    {
        ++at;
    }
    const std::size_t k_Indent = at;
    bool isOrdered = false;
    if (at < line.size() && (line[at] == '-' || line[at] == '*'))
    {
        ++at;
    }
    else if (at < line.size() && IsDigit(line[at]))
    {
        while (at < line.size() && IsDigit(line[at]))
        {
            ++at;
        }
        if (at >= line.size() || line[at] != '.')
        {
            return std::nullopt;
        }
        ++at;
        isOrdered = true;
    }
    else
    {
        return std::nullopt;
    }
    if (at >= line.size() || !IsSpace(line[at]))
    {
        return std::nullopt;
    }
    while (at < line.size() && IsSpace(line[at]))
    {
        ++at;
    }
    return Marker{k_Indent, isOrdered, line.substr(at)};
}

class Converter
{
public:
    Converter(std::string_view text, const MarkdownOptions& options) noexcept : m_Options(options)
    {
        std::string normal;
        for (std::size_t index = 0; index < text.size(); ++index)
        {
            if (text[index] != '\r' || index + 1 >= text.size() || text[index + 1] != '\n')
            {
                normal += text[index];
            }
        }
        for (std::size_t at = 0;;)
        {
            const std::size_t k_End = normal.find('\n', at);
            m_Lines.push_back(normal.substr(at, k_End - at));
            if (k_End == std::string::npos)
            {
                break;
            }
            at = k_End + 1;
        }
    }

    [[nodiscard]]
    auto Convert() noexcept -> RenderResult<std::string>
    {
        std::vector<std::string> out;
        for (std::size_t index = 0; index < m_Lines.size();)
        {
            auto next = Block(out, index);
            if (!next)
            {
                return std::unexpected(std::move(next.error()));
            }
            index = *next;
        }
        if (m_Options.m_RequireTitle && m_Title.empty())
        {
            return Fail(1, "no `#` title");
        }
        std::string html;
        for (std::size_t index = 0; index < out.size(); ++index)
        {
            if (index > 0)
            {
                html += '\n';
            }
            html += out[index];
        }
        return html;
    }

    std::string m_Title;

private:
    // Only the outer conversion publishes the accumulated blocks and title.
    // Each block returns its next line or the first error in source order.
    [[nodiscard]]
    auto Block(std::vector<std::string>& out, std::size_t index) noexcept -> RenderResult<std::size_t>
    {
        const std::string_view k_Line = m_Lines[index];
        if (Strip(k_Line).empty())
        {
            return index + 1;
        }
        if (k_Line.starts_with("```"))
        {
            return Code(out, index);
        }
        if (k_Line.starts_with('#'))
        {
            return Heading(out, k_Line, index);
        }
        if (Lstrip(k_Line).starts_with('|'))
        {
            return Table(out, index);
        }
        if (k_Line.starts_with('>'))
        {
            return Quote(out, index);
        }
        if (MatchMarker(k_Line))
        {
            return List(out, index);
        }
        return Paragraph(out, index);
    }

    [[nodiscard]]
    static auto PlainText(std::string_view text, std::size_t line) noexcept -> RenderResult<std::string>
    {
        if (text.find('\0') != std::string_view::npos)
        {
            return Fail(line, "NUL character in text");
        }
        if (text.find("![") != std::string_view::npos)
        {
            return Fail(line, "images are not supported");
        }
        if (HasRawHtml(text))
        {
            return Fail(line, "raw HTML is not supported");
        }
        return Escape(text, false);
    }

    [[nodiscard]]
    auto InlineText(std::string_view text, std::size_t line) const noexcept -> RenderResult<std::string>
    {
        std::size_t ticks = 0;
        for (const char k_Char : text)
        {
            ticks += static_cast<std::size_t>(k_Char == '`');
        }
        if (ticks % 2 != 0)
        {
            return Fail(line, "unbalanced inline code backtick");
        }
        std::string out;
        std::vector<std::string> held;
        std::string buf;
        std::optional<LinkScan> scan; // built at the first `[`
        for (std::size_t pos = 0; pos < text.size();)
        {
            const char k_Char = text[pos];
            if (k_Char == '`')
            {
                const std::size_t k_End = text.find('`', pos + 1);
                if (k_End == std::string_view::npos) // a link target took the pair's other half
                {
                    return Fail(line, "unbalanced inline code backtick");
                }
                auto prefix = PlainText(buf, line);
                if (!prefix)
                {
                    return prefix;
                }
                out += *prefix;
                buf.clear();
                out += Hold(held, "<code>" + Escape(text.substr(pos + 1, k_End - pos - 1), false) + "</code>");
                pos = k_End + 1;
                continue;
            }
            if (k_Char == '[' && !scan)
            {
                scan.emplace(text);
            }
            const auto k_Match = k_Char == '[' && scan ? MatchLink(text, pos, *scan) : std::nullopt;
            if (k_Match)
            {
                if (buf.ends_with('!'))
                {
                    return Fail(line, "images are not supported");
                }
                auto prefix = PlainText(buf, line);
                if (!prefix)
                {
                    return prefix;
                }
                out += *prefix;
                buf.clear();
                auto label = InlineLabel(k_Match->m_Label, line);
                if (!label)
                {
                    return label;
                }
                auto target = Link(k_Match->m_Target, line);
                if (!target)
                {
                    return target;
                }
                const auto k_Href = Escape(*target, true);
                std::string anchor = "<a href=\"";
                anchor += k_Href;
                anchor += "\">";
                anchor += *label;
                anchor += "</a>";
                out += Hold(held, std::move(anchor));
                pos = k_Match->m_End;
                continue;
            }
            buf += k_Char;
            ++pos;
        }
        auto suffix = PlainText(buf, line);
        if (!suffix)
        {
            return suffix;
        }
        out += *suffix;
        return Unhold(Emphasis(out), held);
    }

    [[nodiscard]]
    static auto InlineLabel(std::string_view label, std::size_t line) noexcept -> RenderResult<std::string>
    {
        std::vector<std::string> held;
        std::string text;
        std::size_t index = 0;
        for (std::size_t at = 0;; ++index)
        {
            const std::size_t k_End = label.find('`', at);
            const auto k_Part = label.substr(at, k_End == std::string_view::npos ? k_End : k_End - at);
            if (index % 2 != 0)
            {
                text += Hold(held, "<code>" + Escape(k_Part, false) + "</code>");
            }
            else
            {
                auto plain = PlainText(k_Part, line);
                if (!plain)
                {
                    return plain;
                }
                text += *plain;
            }
            if (k_End == std::string_view::npos)
            {
                break;
            }
            at = k_End + 1;
        }
        return Unhold(Emphasis(text), held);
    }

    [[nodiscard]]
    auto Link(std::string_view target, std::size_t line) const noexcept -> RenderResult<std::string>
    {
        if (target.starts_with("http://") || target.starts_with("https://") || target.starts_with('#'))
        {
            return std::string(target);
        }
        const auto k_Hash = target.find('#');
        const auto k_Path = target.substr(0, k_Hash);
        const auto k_Anchor = k_Hash == std::string_view::npos ? std::string_view() : target.substr(k_Hash + 1);
        if (!k_Path.ends_with(".md"))
        {
            return Fail(line,
                        "unsupported link target " + Repr(target) + " (only chapter .md paths, #anchors, http(s))");
        }
        if (!m_Options.m_Known.contains(k_Path))
        {
            return Fail(line, "dangling chapter link " + Repr(target));
        }
        if (k_Anchor.empty())
        {
            return HtmlName(k_Path);
        }
        return HtmlName(k_Path) + "#" + std::string(k_Anchor);
    }

    [[nodiscard]]
    auto Heading(std::vector<std::string>& out, std::string_view line, std::size_t index) noexcept
        -> RenderResult<std::size_t>
    {
        const std::size_t k_LineNumber = index + 1;
        std::size_t level = 0;
        while (level < line.size() && line[level] == '#')
        {
            ++level;
        }
        const auto k_Rest = line.substr(level);
        if (level > 3 || k_Rest.empty() || k_Rest[0] != ' ')
        {
            return Fail(k_LineNumber, "bad heading (ATX `#` to `###` followed by a space)");
        }
        const std::size_t k_Lead = k_Rest.find_first_not_of(' ');
        std::string_view text;
        if (k_Lead == std::string_view::npos)
        {
            if (k_Rest.size() < 2)
            {
                return Fail(k_LineNumber, "bad heading (ATX `#` to `###` followed by a space)");
            }
            text = " ";
        }
        else
        {
            text = k_Rest.substr(k_Lead);
            text = text.substr(0, text.find_last_not_of(' ') + 1);
        }
        if (level == 1)
        {
            if (!m_Title.empty())
            {
                return Fail(k_LineNumber, "more than one `#` title");
            }
            m_Title = WithoutMarks(text);
        }
        const auto k_Base = Slug(WithoutMarks(text));
        auto ident = k_Base;
        for (int suffix = 2; m_Ids.contains(ident); ++suffix)
        {
            ident = k_Base + "-" + std::to_string(suffix);
        }
        m_Ids.insert(ident);
        const auto k_Tag = std::to_string(level);
        auto rendered = InlineText(text, k_LineNumber);
        if (!rendered)
        {
            return std::unexpected(std::move(rendered.error()));
        }
        out.push_back("<h" + k_Tag + " id=\"" + ident + "\">" + *rendered + "</h" + k_Tag + ">");
        return index + 1;
    }

    [[nodiscard]]
    static auto Badge(std::string_view info) noexcept -> std::string
    {
        const auto k_Words = SplitWords(info);
        if (k_Words.empty() || k_Words[0] != "agni")
        {
            return "";
        }
        for (std::size_t at = info.find("expect-error="); at != std::string_view::npos;
             at = info.find("expect-error=", at + 1))
        {
            const std::size_t k_Start = at + 13;
            std::size_t end = k_Start;
            while (end < info.size() && IsWord(info[end]))
            {
                ++end;
            }
            if (end > k_Start)
            {
                return "error " + std::string(info.substr(k_Start, end - k_Start));
            }
        }
        if (info.find("expect-panic") != std::string_view::npos)
        {
            return "run, panics";
        }
        const auto k_Has = [&](std::string_view word) noexcept
        {
            for (const auto k_Each : k_Words)
            {
                if (k_Each == word)
                {
                    return true;
                }
            }
            return false;
        };
        if (k_Has("ignore"))
        {
            return "not run";
        }
        return k_Has("run") ? "run" : "check";
    }

    [[nodiscard]]
    auto Code(std::vector<std::string>& out, std::size_t index) const noexcept -> RenderResult<std::size_t>
    {
        const auto k_Info = Strip(std::string_view(m_Lines[index]).substr(3));
        const std::size_t k_Start = index + 1;
        std::string body;
        for (++index; index < m_Lines.size() && !m_Lines[index].starts_with("```"); ++index)
        {
            if (index != k_Start)
            {
                body += '\n';
            }
            body += m_Lines[index];
        }
        if (index >= m_Lines.size())
        {
            return Fail(k_Start, "unterminated code fence");
        }
        const auto k_Mark = Badge(k_Info);
        std::string caption;
        if (!k_Mark.empty())
        {
            caption = "<div class=\"cap\"><span class=\"badge\">" + Escape(k_Mark, false) + "</span>";
            for (std::size_t at = k_Info.find("file="); at != std::string_view::npos; at = k_Info.find("file=", at + 1))
            {
                std::size_t end = at + 5;
                while (end < k_Info.size() && !IsSpace(k_Info[end]))
                {
                    ++end;
                }
                if ((at == 0 || !IsWord(k_Info[at - 1])) && end > at + 5)
                {
                    caption +=
                        " <span class=\"file\">" + Escape(k_Info.substr(at + 5, end - at - 5), false) + "</span>";
                    break;
                }
            }
            caption += "</div>";
        }
        const auto k_Words = SplitWords(k_Info);
        const std::string k_ClassAttr = k_Words.empty() ? "" : " class=\"lang-" + Escape(k_Words[0], true) + "\"";
        out.push_back("<div class=\"code\">" + caption + "<pre><code" + k_ClassAttr + ">" + Escape(body, false) +
                      "</code></pre></div>");
        return index + 1;
    }

    [[nodiscard]]
    static auto Cells(std::string_view row) noexcept -> std::vector<std::string>
    {
        const auto k_Inner = row.size() >= 2 && row.ends_with('|') ? row.substr(1, row.size() - 2)
                                                                   : row.substr(std::min<std::size_t>(1, row.size()));
        std::vector<std::string> parts;
        std::string cur;
        bool inTick = false;
        for (std::size_t index = 0; index < k_Inner.size();)
        {
            const char k_Char = k_Inner[index];
            if (k_Char == '\\' && k_Inner.substr(index + 1, 1) == "|")
            {
                cur += '|';
                index += 2;
                continue;
            }
            if (k_Char == '`')
            {
                inTick = !inTick;
            }
            if (k_Char == '|' && !inTick)
            {
                parts.emplace_back(Strip(cur));
                cur.clear();
            }
            else
            {
                cur += k_Char;
            }
            ++index;
        }
        parts.emplace_back(Strip(cur));
        return parts;
    }

    [[nodiscard]]
    auto Table(std::vector<std::string>& out, std::size_t index) const noexcept -> RenderResult<std::size_t>
    {
        std::vector<std::string_view> rows;
        const std::size_t k_Start = index;
        for (; index < m_Lines.size() && Lstrip(m_Lines[index]).starts_with('|'); ++index)
        {
            rows.push_back(Strip(m_Lines[index]));
        }
        const auto k_IsSeparator = [](std::string_view row) noexcept
        {
            if (row.size() < 3 || row.front() != '|' || row.back() != '|')
            {
                return false;
            }
            for (const char k_Char : row.substr(1, row.size() - 2))
            {
                if (!IsSpace(k_Char) && k_Char != ':' && k_Char != '|' && k_Char != '-')
                {
                    return false;
                }
            }
            return true;
        };
        if (rows.size() < 2 || !k_IsSeparator(rows[1]))
        {
            return Fail(k_Start + 1, "table needs a header row and a `|---|` separator");
        }
        const auto k_Head = Cells(rows[0]);
        std::string html = "<table><thead><tr>";
        for (const auto& cell : k_Head)
        {
            auto rendered = InlineText(cell, k_Start + 1);
            if (!rendered)
            {
                return std::unexpected(std::move(rendered.error()));
            }
            html += "<th>" + *rendered + "</th>";
        }
        out.push_back(html + "</tr></thead><tbody>");
        for (std::size_t offset = 2; offset < rows.size(); ++offset)
        {
            const auto k_Row = Cells(rows[offset]);
            if (k_Row.size() != k_Head.size())
            {
                return Fail(k_Start + offset + 1, "table row has " + std::to_string(k_Row.size()) +
                                                      " cells, header has " + std::to_string(k_Head.size()));
            }
            html = "<tr>";
            for (const auto& cell : k_Row)
            {
                auto rendered = InlineText(cell, k_Start + offset + 1);
                if (!rendered)
                {
                    return std::unexpected(std::move(rendered.error()));
                }
                html += "<td>" + *rendered + "</td>";
            }
            out.push_back(html + "</tr>");
        }
        out.emplace_back("</tbody></table>");
        return index;
    }

    [[nodiscard]]
    auto Quote(std::vector<std::string>& out, std::size_t index) const noexcept -> RenderResult<std::size_t>
    {
        const std::size_t k_Start = index;
        std::string text;
        for (; index < m_Lines.size() && m_Lines[index].starts_with('>'); ++index)
        {
            if (index != k_Start)
            {
                text += ' ';
            }
            text += Strip(std::string_view(m_Lines[index]).substr(1));
        }
        auto rendered = InlineText(text, k_Start + 1);
        if (!rendered)
        {
            return std::unexpected(std::move(rendered.error()));
        }
        out.push_back("<blockquote class=\"note\"><p>" + *rendered + "</p></blockquote>");
        return index;
    }

    [[nodiscard]]
    auto List(std::vector<std::string>& out, std::size_t index) const noexcept -> RenderResult<std::size_t>
    {
        struct Item
        {
            std::size_t m_Indent = 0;
            bool m_IsOrdered = false;
            std::string m_Text;
            std::size_t m_Line = 0;
        };
        std::vector<Item> items;
        for (; index < m_Lines.size(); ++index)
        {
            const std::string_view k_Line = m_Lines[index];
            if (const auto k_Marker = MatchMarker(k_Line))
            {
                items.push_back({k_Marker->m_Indent, k_Marker->m_IsOrdered, std::string(k_Marker->m_Rest), index + 1});
            }
            else if (!Strip(k_Line).empty() && k_Line.starts_with(' ') && !items.empty())
            {
                items.back().m_Text += ' ';
                items.back().m_Text += Strip(k_Line);
            }
            else
            {
                break;
            }
        }
        std::vector<std::pair<std::size_t, std::string>> stack;
        for (const auto& item : items)
        {
            const std::string k_Tag = item.m_IsOrdered ? "ol" : "ul";
            while (!stack.empty() && item.m_Indent < stack.back().first)
            {
                out.push_back("</li></" + stack.back().second + ">");
                stack.pop_back();
            }
            if (!stack.empty() && item.m_Indent == stack.back().first)
            {
                out.emplace_back("</li>");
            }
            else if (stack.empty() || item.m_Indent > stack.back().first)
            {
                out.push_back("<" + k_Tag + ">");
                stack.emplace_back(item.m_Indent, k_Tag);
            }
            auto rendered = InlineText(item.m_Text, item.m_Line);
            if (!rendered)
            {
                return std::unexpected(std::move(rendered.error()));
            }
            out.push_back("<li>" + *rendered);
        }
        while (!stack.empty())
        {
            out.push_back("</li></" + stack.back().second + ">");
            stack.pop_back();
        }
        return index;
    }

    [[nodiscard]]
    auto Paragraph(std::vector<std::string>& out, std::size_t index) const noexcept -> RenderResult<std::size_t>
    {
        const std::size_t k_Start = index;
        std::string text;
        for (; index < m_Lines.size(); ++index)
        {
            const std::string_view k_Line = m_Lines[index];
            const auto k_Marker = MatchMarker(k_Line);
            if (Strip(k_Line).empty() || k_Line.starts_with("```") || k_Line.starts_with('#') ||
                k_Line.starts_with('>') || k_Line.starts_with('|') || (k_Marker && k_Marker->m_Indent == 0))
            {
                break;
            }
            if (index != k_Start)
            {
                text += ' ';
            }
            text += Strip(k_Line);
        }
        auto rendered = InlineText(text, k_Start + 1);
        if (!rendered)
        {
            return std::unexpected(std::move(rendered.error()));
        }
        out.push_back("<p>" + *rendered + "</p>");
        return index;
    }

    const MarkdownOptions& m_Options;
    std::vector<std::string> m_Lines;
    std::set<std::string> m_Ids;
};

} // namespace

[[nodiscard]]
auto RenderMarkdown(std::string_view text, const MarkdownOptions& options) noexcept -> Markdown
{
    Converter converter(text, options);
    auto html = converter.Convert();
    Markdown result;
    if (!html)
    {
        const auto& failure = html.error();
        result.m_Error = std::to_string(failure.m_Line) + ": " + failure.m_Message;
        return result;
    }
    result.m_Html = std::move(*html);
    result.m_Title = std::move(converter.m_Title);
    return result;
}

} // namespace Agni::Doc
