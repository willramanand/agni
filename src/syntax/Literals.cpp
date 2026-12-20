#include "syntax/Literals.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"
#include "utf8.h"

namespace Agni
{

namespace
{
void FailLiteral(Source& source, std::string code, std::string message, Span span)
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}
} // namespace

// Raw literal `"""..."""` (C# 11 rules, history.md#string-format F0; the lexer
// found the extent). No escapes. Single-line: opening and closing run on one
// line, content between. Multi-line: the opening run ends its line, the closing
// run starts its own line after whitespace W; every content line starts with W
// (blank lines may be shorter), W is removed, the first and last newline are
// not part of the value, CRLF reads as LF (D561).
static auto TryDecodeRaw(Source& source, const Token& token, const std::vector<RawHoleMark>* marks, std::string& out)
    -> bool
{
    out.clear();
    const std::string_view k_Text = token.m_Text;
    const size_t k_Quotes = k_Text.find_first_not_of('"');
    // A text offset past a masked hole's marker stands `length - 1` source bytes
    // further on.
    const auto k_SourceOffset = [&](size_t at)
    {
        size_t shifted = at;
        if (marks)
        {
            for (const auto& mark : *marks)
            {
                if (mark.m_At < at)
                {
                    shifted += mark.m_Length - 1;
                }
            }
        }
        return token.m_Span.m_Start + shifted;
    };
    const auto k_Fail = [&](size_t from, size_t to, const std::string& message)
    {
        FailLiteral(source, "E0007", message, {k_SourceOffset(from), k_SourceOffset(to)});
    };
    if (k_Quotes == std::string_view::npos || k_Text.size() < 2 * k_Quotes)
    {
        k_Fail(0, k_Text.size(), "expected a complete raw text literal");
        return false;
    }
    const std::string_view k_Body = k_Text.substr(k_Quotes, k_Text.size() - 2 * k_Quotes);
    const size_t k_FirstBreak = k_Body.find_first_of("\r\n");
    if (k_FirstBreak == std::string_view::npos)
    {
        if (k_Body.empty())
        {
            k_Fail(0, k_Text.size(), "a single-line raw text literal needs content");
            return false;
        }
        out.assign(k_Body);
        return true;
    }
    if (k_Body.substr(0, k_FirstBreak).find_first_not_of(" \t") != std::string_view::npos)
    {
        k_Fail(k_Quotes, k_Quotes + k_FirstBreak,
               "a multi-line raw text literal starts on the line after its opening "
               "quotes");
        return false;
    }
    // D561: a lone CR anywhere in a multi-line raw literal is an error (CRLF
    // reads as LF).
    for (size_t at = k_Body.find('\r'); at != std::string_view::npos; at = k_Body.find('\r', at + 1))
    {
        if (k_Body.compare(at, 2, "\r\n") != 0)
        {
            k_Fail(k_Quotes + at, k_Quotes + at + 1, "a multi-line raw text literal holds a lone CR");
            return false;
        }
    }
    // Split into lines (LF or CRLF), each with its offset in `text`.
    std::vector<std::pair<size_t, std::string_view>> lines;
    for (size_t at = k_FirstBreak; at < k_Body.size();)
    {
        at += k_Body.compare(at, 2, "\r\n") == 0 ? 2 : 1;
        size_t end = k_Body.find_first_of("\r\n", at);
        if (end == std::string_view::npos)
        {
            end = k_Body.size();
        }
        lines.push_back({k_Quotes + at, k_Body.substr(at, end - at)});
        at = end;
        if (at == k_Body.size())
        {
            break;
        }
    }
    const auto [k_ClosingAt, k_Indent] = lines.back();
    if (k_Indent.find_first_not_of(" \t") != std::string_view::npos)
    {
        k_Fail(k_ClosingAt, k_ClosingAt + k_Indent.size(),
               "the closing quotes of a multi-line raw text literal start their own "
               "line");
        return false;
    }
    if (lines.size() < 2)
    {
        // C# rejects `"""` + newline + `"""` too: a multi-line literal needs a
        // content line.
        k_Fail(0, k_Text.size(), "a multi-line raw text literal needs at least one content line");
        return false;
    }
    std::string result;
    for (size_t i = 0; i + 1 < lines.size(); ++i)
    {
        const auto [k_At, k_Line] = lines[i];
        if (k_Line.starts_with(k_Indent))
        {
            result.append(k_Line.substr(k_Indent.size()));
        }
        else if (k_Line.find_first_not_of(" \t") != std::string_view::npos || !k_Indent.starts_with(k_Line))
        {
            k_Fail(k_At, k_At + k_Line.size(), "each raw text line starts with the closing line's indentation");
            return false;
        }
        if (i + 2 < lines.size())
        {
            result += '\n';
        }
    }
    out = std::move(result);
    return true;
}
auto TryDecodeRawMasked(Source& source, const Token& token, const std::vector<RawHoleMark>& marks, std::string& out)
    -> bool
{
    return TryDecodeRaw(source, token, &marks, out);
}
auto TryDecodeText(Source& source, const Token& token, std::string& out) -> bool
{
    out.clear();
    if (token.m_Kind == Token::Kind::Text && token.m_Text.starts_with("\"\"\""))
    {
        return TryDecodeRaw(source, token, nullptr, out);
    }
    if (token.m_Kind != Token::Kind::Text || token.m_Text.size() < 2 || token.m_Text.front() != '"' ||
        token.m_Text.back() != '"')
    {
        FailLiteral(source, "E0007", "expected a complete text literal", token.m_Span);
        return false;
    }
    // A token whose span covers exactly its text (a source literal, an
    // interpolation segment without `{{` / `}}`) reports an escape error at the
    // escape; else at the whole token.
    const bool k_Exact = token.m_Span.m_End - token.m_Span.m_Start == token.m_Text.size();
    size_t escape = 0;
    const auto k_Where = [&](size_t end)
    {
        return k_Exact ? Span{token.m_Span.m_Start + escape,
                              token.m_Span.m_Start + std::min(end + 1, token.m_Text.size() - 1)}
                       : token.m_Span;
    };
    std::string result;
    for (size_t i = 1; i + 1 < token.m_Text.size(); ++i)
    {
        char c = token.m_Text[i];
        if (c != '\\')
        {
            result += c;
            continue;
        }
        escape = i;
        if (++i + 1 >= token.m_Text.size())
        {
            FailLiteral(source, "E0007", "incomplete text escape", k_Where(i));
            return false;
        }
        c = token.m_Text[i];
        if (c == 'n')
        {
            result += '\n';
        }
        else if (c == 'r')
        {
            result += '\r';
        }
        else if (c == 't')
        {
            result += '\t';
        }
        else if (c == '0')
        {
            result += '\0';
        }
        else if (c == '\\' || c == '"' || c == '\'')
        {
            result += c;
        }
        else if (c == 'u')
        {
            ++i;
            if (i + 1 >= token.m_Text.size() || token.m_Text[i] != '{')
            {
                FailLiteral(source, "E0007", "Unicode escapes require \\u{HEX}", k_Where(i));
                return false;
            }
            uint32_t point = 0;
            size_t digits = 0;
            ++i;
            while (i + 1 < token.m_Text.size() && token.m_Text[i] != '}')
            {
                c = token.m_Text[i];
                const uint32_t k_Digit = c >= '0' && c <= '9'   ? static_cast<uint32_t>(c - '0')
                                         : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a' + 10)
                                         : c >= 'A' && c <= 'F' ? static_cast<uint32_t>(c - 'A' + 10)
                                                                : 16;
                if (k_Digit == 16 || ++digits > 6)
                {
                    FailLiteral(source, "E0007", "invalid Unicode escape", k_Where(i));
                    return false;
                }
                point = point * 16 + k_Digit;
                ++i;
            }
            std::array<unsigned char, 4> encoded{};
            const auto k_Width = crux_utf8_encode(point, encoded.data());
            if (!digits || i + 1 >= token.m_Text.size() || k_Width == 0)
            {
                FailLiteral(source, "E0007", "Unicode escape must contain a valid scalar", k_Where(i));
                return false;
            }
            for (size_t k = 0; k < k_Width; ++k)
            {
                result.push_back(static_cast<char>(encoded[k]));
            }
        }
        else
        {
            FailLiteral(source, "E0007", "unknown text escape", k_Where(i));
            return false;
        }
    }
    out = std::move(result);
    return true;
}
auto TryDecodeCText(Source& source, const Token& token, std::string& out) -> bool
{
    out.clear();
    if (token.m_Kind != Token::Kind::Text || token.m_Text.size() < 3 ||
        (token.m_Text.front() != 'c' && token.m_Text.front() != 'w'))
    {
        FailLiteral(source, "E0007", "expected a complete C string literal", token.m_Span);
        return false;
    }
    const Token k_Body{token.m_Text.substr(1), {token.m_Span.m_Start + 1, token.m_Span.m_End}, Token::Kind::Text};
    std::string result;
    if (!TryDecodeText(source, k_Body, result))
    {
        return false;
    }
    if (const auto k_Nul = result.find('\0'); k_Nul != std::string::npos)
    {
        FailLiteral(source, "E0010",
                    "a C string literal cannot contain a NUL (`\\0`): C reads it "
                    "as the end; "
                    "pass a byte slice and a length instead",
                    token.m_Span);
        return false;
    }
    out = std::move(result);
    return true;
}
static auto HexDigit(char d) -> uint32_t
{
    return d >= '0' && d <= '9'   ? static_cast<uint32_t>(d - '0')
           : d >= 'a' && d <= 'f' ? static_cast<uint32_t>(d - 'a' + 10)
           : d >= 'A' && d <= 'F' ? static_cast<uint32_t>(d - 'A' + 10)
                                  : 16;
}
auto TryDecodeByteText(Source& source, const Token& token, std::string& out) -> bool
{
    out.clear();
    const std::string_view k_Text = token.m_Text;
    if (token.m_Kind != Token::Kind::Text || k_Text.size() < 3 || !k_Text.starts_with("b\"") || k_Text.back() != '"')
    {
        FailLiteral(source, "E0007", "expected a complete byte string literal", token.m_Span);
        return false;
    }
    const bool k_Exact = token.m_Span.m_End - token.m_Span.m_Start == k_Text.size();
    const auto k_Where = [&](size_t from, size_t to)
    {
        return k_Exact ? Span{token.m_Span.m_Start + from, token.m_Span.m_Start + std::min(to, k_Text.size())}
                       : token.m_Span;
    };
    std::string result;
    for (size_t i = 2; i + 1 < k_Text.size(); ++i)
    {
        const char k_C = k_Text[i];
        if (static_cast<unsigned char>(k_C) >= 0x80)
        {
            FailLiteral(source, "E0009", "byte string literal must be ASCII; write other bytes as \\xNN",
                        k_Where(i, i + 1));
            return false;
        }
        if (k_C != '\\')
        {
            result += k_C;
            continue;
        }
        const size_t k_Escape = i;
        if (++i + 1 >= k_Text.size())
        {
            FailLiteral(source, "E0007", "incomplete byte string escape", k_Where(k_Escape, i + 1));
            return false;
        }
        const char k_E = k_Text[i];
        if (k_E == 'n')
        {
            result += '\n';
        }
        else if (k_E == 'r')
        {
            result += '\r';
        }
        else if (k_E == 't')
        {
            result += '\t';
        }
        else if (k_E == '0')
        {
            result += '\0';
        }
        else if (k_E == '\\' || k_E == '"' || k_E == '\'')
        {
            result += k_E;
        }
        else if (k_E == 'x')
        {
            const uint32_t k_High = i + 2 < k_Text.size() ? HexDigit(k_Text[i + 1]) : 16;
            const uint32_t k_Low = i + 3 < k_Text.size() ? HexDigit(k_Text[i + 2]) : 16;
            if (k_High == 16 || k_Low == 16)
            {
                FailLiteral(source, "E0007", "a byte escape is \\x and exactly two hex digits",
                            k_Where(k_Escape, i + 3));
                return false;
            }
            result += static_cast<char>(k_High * 16 + k_Low);
            i += 2;
        }
        else if (k_E == 'u')
        {
            FailLiteral(source, "E0007", "a byte string literal has no \\u{...}; write UTF-8 bytes as \\xNN",
                        k_Where(k_Escape, i + 1));
            return false;
        }
        else
        {
            FailLiteral(source, "E0007", "unknown escape in byte string literal", k_Where(k_Escape, i + 1));
            return false;
        }
    }
    out = std::move(result);
    return true;
}
auto TryScanCharLiteral(Source& source, size_t& at, uint32_t& out) -> bool
{
    out = 0;
    const std::string& text = source.m_Text;
    const size_t k_Start = at;
    const bool k_Byte = text[at] == 'b';
    at += k_Byte ? 2 : 1;
    const char* what = k_Byte ? "byte literal" : "char literal";
    const auto k_Fail = [&](const std::string& message)
    {
        FailLiteral(source, "E0008", message, {k_Start, std::min(at + 1, text.size())});
    };
    if (at >= text.size() || text[at] == '\n' || text[at] == '\r')
    {
        k_Fail(std::string("unterminated ") + what);
        return false;
    }
    if (text[at] == '\'')
    {
        k_Fail(std::string("empty ") + what + "; it holds exactly one scalar");
        return false;
    }
    uint32_t value = 0;
    bool escapedScalar = false;
    bool hexByte = false;
    if (text[at] == '\\')
    {
        if (++at >= text.size())
        {
            k_Fail(std::string("unterminated ") + what);
            return false;
        }
        const char k_C = text[at++];
        if (k_C == 'n')
        {
            value = '\n';
        }
        else if (k_C == 'r')
        {
            value = '\r';
        }
        else if (k_C == 't')
        {
            value = '\t';
        }
        else if (k_C == '0')
        {
            value = 0;
        }
        else if (k_C == '\\' || k_C == '\'' || k_C == '"')
        {
            value = static_cast<unsigned char>(k_C);
        }
        else if (k_C == 'x' && k_Byte)
        {
            // R6a.9g (D-C281): `b'\xNN'` names any byte, 0x00..=0xFF.
            const uint32_t k_High = at < text.size() ? HexDigit(text[at]) : 16;
            const uint32_t k_Low = at + 1 < text.size() ? HexDigit(text[at + 1]) : 16;
            if (k_High == 16 || k_Low == 16)
            {
                k_Fail("a byte escape is \\x and exactly two hex digits");
                return false;
            }
            value = k_High * 16 + k_Low;
            hexByte = true;
            at += 2;
        }
        else if (k_C == 'u')
        {
            escapedScalar = true;
            if (at >= text.size() || text[at] != '{')
            {
                k_Fail("Unicode escapes require \\u{HEX}");
                return false;
            }
            ++at;
            size_t digits = 0;
            while (at < text.size() && text[at] != '}')
            {
                const uint32_t k_Digit = HexDigit(text[at]);
                if (k_Digit == 16 || ++digits > 6)
                {
                    k_Fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
                    return false;
                }
                value = value * 16 + k_Digit;
                ++at;
            }
            if (at >= text.size() || digits == 0)
            {
                k_Fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
                return false;
            }
            ++at;
            if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            {
                k_Fail("Unicode escape is not a scalar value (surrogate or above "
                       "0x10FFFF)");
                return false;
            }
        }
        else
        {
            k_Fail(std::string("unknown escape in ") + what);
            return false;
        }
    }
    else
    {
        std::array<unsigned char, 4> chunk{};
        const size_t k_Remaining = text.size() - at;
        const size_t k_Count = k_Remaining < chunk.size() ? k_Remaining : chunk.size();
        for (size_t k = 0; k < k_Count; ++k)
        {
            chunk[k] = static_cast<unsigned char>(text[at + k]);
        }
        const auto k_Decoded = crux_utf8_decode(chunk.data(), k_Count);
        if (k_Decoded.width == 0)
        {
            k_Fail(std::string(what) + " is not valid UTF-8");
            return false;
        }
        value = k_Decoded.value;
        at += k_Decoded.width;
    }
    if (at >= text.size() || text[at] != '\'')
    {
        // AX (D-C250): `'a` followed by a non-quote reads as a Rust lifetime: name
        // the Agni form.
        const auto k_Word = [](char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        };
        size_t end = at;
        while (end < text.size() && k_Word(text[end]))
        {
            ++end;
        }
        if (!k_Byte && !escapedScalar && value < 0x80 && k_Word(static_cast<char>(value)) &&
            (end >= text.size() || text[end] != '\''))
        {
            const Span k_Span{k_Start, std::min(at + 1, text.size())};
            Diagnostic diagnostic{"E0008", "char literal holds exactly one scalar; use a text literal for more", k_Span,
                                  source.Locate(k_Span)};
            diagnostic.m_Related.push_back({source.Locate(k_Span),
                                            "Agni has no lifetime parameters (`'a`); a returned borrow "
                                            "names its source with `from param` after the result type"});
            RecordFailure(source, std::move(diagnostic));
            return false;
        }
        k_Fail(std::string(what) + " holds exactly one scalar; use a text literal for more");
        return false;
    }
    ++at;
    if (k_Byte && !hexByte && (value > 0x7f || escapedScalar))
    {
        FailLiteral(source, "E0009", "byte literal must be ASCII (0..=0x7F); write other bytes as b'\\xNN'",
                    {k_Start, at});
        return false;
    }
    out = value;
    return true;
}

auto ScanCharLiteral(Source& source, size_t& at) -> uint32_t
{
    uint32_t out = 0;
    if (!TryScanCharLiteral(source, at, out))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto DecodeText(Source& source, const Token& token) -> std::string
{
    std::string out;
    if (!TryDecodeText(source, token, out))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto DecodeByteText(Source& source, const Token& token) -> std::string
{
    std::string out;
    if (!TryDecodeByteText(source, token, out))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}

} // namespace Agni
