#include "syntax/literals.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/token.h"
#include "utf8.h"

namespace crux {

// Raw literal `"""..."""` (C# 11 rules, history.md#string-format F0; the lexer found the extent).
// No escapes. Single-line: opening and closing run on one line, content between. Multi-line: the
// opening run ends its line, the closing run starts its own line after whitespace W; every
// content line starts with W (blank lines may be shorter), W is removed, the first and last
// newline are not part of the value, CRLF reads as LF (D561).
static std::string decode_raw(Source& source, const Token& token,
                              const std::vector<RawHoleMark>* marks = nullptr) {
    const std::string_view text = token.text;
    const size_t quotes = text.find_first_not_of('"');
    // A text offset past a masked hole's marker stands `length - 1` source bytes further on.
    const auto source_offset = [&](size_t at) {
        size_t shifted = at;
        if (marks) {
            for (const auto& mark : *marks) {
                if (mark.at < at) {
                    shifted += mark.length - 1;
                }
            }
        }
        return token.span.start + shifted;
    };
    const auto fail = [&](size_t from, size_t to, const std::string& message) {
        source.fail("E0007", message, {source_offset(from), source_offset(to)});
    };
    if (quotes == std::string_view::npos || text.size() < 2 * quotes) {
        fail(0, text.size(), "expected a complete raw text literal");
    }
    const std::string_view body = text.substr(quotes, text.size() - 2 * quotes);
    const size_t first_break = body.find_first_of("\r\n");
    if (first_break == std::string_view::npos) {
        if (body.empty()) {
            fail(0, text.size(), "a single-line raw text literal needs content");
        }
        return std::string(body);
    }
    if (body.substr(0, first_break).find_first_not_of(" \t") != std::string_view::npos) {
        fail(quotes, quotes + first_break,
             "a multi-line raw text literal starts on the line after its opening quotes");
    }
    // D561: a lone CR anywhere in a multi-line raw literal is an error (CRLF reads as LF).
    for (size_t at = body.find('\r'); at != std::string_view::npos; at = body.find('\r', at + 1)) {
        if (body.compare(at, 2, "\r\n") != 0) {
            fail(quotes + at, quotes + at + 1, "a multi-line raw text literal holds a lone CR");
        }
    }
    // Split into lines (LF or CRLF), each with its offset in `text`.
    std::vector<std::pair<size_t, std::string_view>> lines;
    for (size_t at = first_break; at < body.size();) {
        at += body.compare(at, 2, "\r\n") == 0 ? 2 : 1;
        size_t end = body.find_first_of("\r\n", at);
        if (end == std::string_view::npos) {
            end = body.size();
        }
        lines.push_back({quotes + at, body.substr(at, end - at)});
        at = end;
        if (at == body.size()) {
            break;
        }
    }
    const auto [closing_at, indent] = lines.back();
    if (indent.find_first_not_of(" \t") != std::string_view::npos) {
        fail(closing_at, closing_at + indent.size(),
             "the closing quotes of a multi-line raw text literal start their own line");
    }
    if (lines.size() < 2) {
        // C# rejects `"""` + newline + `"""` too: a multi-line literal needs a content line.
        fail(0, text.size(), "a multi-line raw text literal needs at least one content line");
    }
    std::string result;
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        const auto [at, line] = lines[i];
        if (line.starts_with(indent)) {
            result.append(line.substr(indent.size()));
        } else if (line.find_first_not_of(" \t") != std::string_view::npos ||
                   !indent.starts_with(line)) {
            fail(at, at + line.size(),
                 "each raw text line starts with the closing line's indentation");
        }
        if (i + 2 < lines.size()) {
            result += '\n';
        }
    }
    return result;
}
std::string decode_raw_masked(Source& source, const Token& token,
                              const std::vector<RawHoleMark>& marks) {
    return decode_raw(source, token, &marks);
}
std::string decode_text(Source& source, const Token& token) {
    if (token.kind == Token::Text && token.text.starts_with("\"\"\"")) {
        return decode_raw(source, token);
    }
    if (token.kind != Token::Text || token.text.size() < 2 || token.text.front() != '"' ||
        token.text.back() != '"') {
        source.fail("E0007", "expected a complete text literal", token.span);
    }
    // A token whose span covers exactly its text (a source literal, an interpolation segment
    // without `{{` / `}}`) reports an escape error at the escape; else at the whole token.
    const bool exact = token.span.end - token.span.start == token.text.size();
    size_t escape = 0;
    const auto where = [&](size_t end) {
        return exact ? Span{token.span.start + escape,
                            token.span.start + std::min(end + 1, token.text.size() - 1)}
                     : token.span;
    };
    std::string result;
    for (size_t i = 1; i + 1 < token.text.size(); ++i) {
        char c = token.text[i];
        if (c != '\\') {
            result += c;
            continue;
        }
        escape = i;
        if (++i + 1 >= token.text.size()) {
            source.fail("E0007", "incomplete text escape", where(i));
        }
        c = token.text[i];
        if (c == 'n') {
            result += '\n';
        } else if (c == 'r') {
            result += '\r';
        } else if (c == 't') {
            result += '\t';
        } else if (c == '0') {
            result += '\0';
        } else if (c == '\\' || c == '"' || c == '\'') {
            result += c;
        } else if (c == 'u') {
            ++i;
            if (i + 1 >= token.text.size() || token.text[i] != '{') {
                source.fail("E0007", "Unicode escapes require \\u{HEX}", where(i));
            }
            uint32_t point = 0;
            size_t digits = 0;
            ++i;
            while (i + 1 < token.text.size() && token.text[i] != '}') {
                c = token.text[i];
                uint32_t digit = c >= '0' && c <= '9'   ? static_cast<uint32_t>(c - '0')
                                 : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a' + 10)
                                 : c >= 'A' && c <= 'F' ? static_cast<uint32_t>(c - 'A' + 10)
                                                        : 16;
                if (digit == 16 || ++digits > 6) {
                    source.fail("E0007", "invalid Unicode escape", where(i));
                }
                point = point * 16 + digit;
                ++i;
            }
            std::array<unsigned char, 4> encoded{};
            const auto width = crux_utf8_encode(point, encoded.data());
            if (!digits || i + 1 >= token.text.size() || width == 0) {
                source.fail("E0007", "Unicode escape must contain a valid scalar", where(i));
            }
            result.append(reinterpret_cast<const char*>(encoded.data()), width);
        } else {
            source.fail("E0007", "unknown text escape", where(i));
        }
    }
    return result;
}
std::string decode_c_text(Source& source, const Token& token) {
    if (token.kind != Token::Text || token.text.size() < 3 ||
        (token.text.front() != 'c' && token.text.front() != 'w')) {
        source.fail("E0007", "expected a complete C string literal", token.span);
    }
    const Token body{token.text.substr(1), {token.span.start + 1, token.span.end}, Token::Text};
    auto result = decode_text(source, body);
    if (const auto nul = result.find('\0'); nul != std::string::npos) {
        source.fail("E0010",
                    "a C string literal cannot contain a NUL (`\\0`): C reads it as the end; "
                    "pass a byte slice and a length instead",
                    token.span);
    }
    return result;
}
static uint32_t hex_digit(char d) {
    return d >= '0' && d <= '9'   ? static_cast<uint32_t>(d - '0')
           : d >= 'a' && d <= 'f' ? static_cast<uint32_t>(d - 'a' + 10)
           : d >= 'A' && d <= 'F' ? static_cast<uint32_t>(d - 'A' + 10)
                                  : 16;
}
std::string decode_byte_text(Source& source, const Token& token) {
    const std::string_view text = token.text;
    if (token.kind != Token::Text || text.size() < 3 || !text.starts_with("b\"") ||
        text.back() != '"') {
        source.fail("E0007", "expected a complete byte string literal", token.span);
    }
    const bool exact = token.span.end - token.span.start == text.size();
    const auto where = [&](size_t from, size_t to) {
        return exact ? Span{token.span.start + from, token.span.start + std::min(to, text.size())}
                     : token.span;
    };
    std::string result;
    for (size_t i = 2; i + 1 < text.size(); ++i) {
        const char c = text[i];
        if (static_cast<unsigned char>(c) >= 0x80) {
            source.fail("E0009", "byte string literal must be ASCII; write other bytes as \\xNN",
                        where(i, i + 1));
        }
        if (c != '\\') {
            result += c;
            continue;
        }
        const size_t escape = i;
        if (++i + 1 >= text.size()) {
            source.fail("E0007", "incomplete byte string escape", where(escape, i + 1));
        }
        const char e = text[i];
        if (e == 'n') {
            result += '\n';
        } else if (e == 'r') {
            result += '\r';
        } else if (e == 't') {
            result += '\t';
        } else if (e == '0') {
            result += '\0';
        } else if (e == '\\' || e == '"' || e == '\'') {
            result += e;
        } else if (e == 'x') {
            const uint32_t high = i + 2 < text.size() ? hex_digit(text[i + 1]) : 16;
            const uint32_t low = i + 3 < text.size() ? hex_digit(text[i + 2]) : 16;
            if (high == 16 || low == 16) {
                source.fail("E0007", "a byte escape is \\x and exactly two hex digits",
                            where(escape, i + 3));
            }
            result += static_cast<char>(high * 16 + low);
            i += 2;
        } else if (e == 'u') {
            source.fail("E0007",
                        "a byte string literal has no \\u{...}; write UTF-8 bytes as \\xNN",
                        where(escape, i + 1));
        } else {
            source.fail("E0007", "unknown escape in byte string literal", where(escape, i + 1));
        }
    }
    return result;
}
uint32_t scan_char_literal(Source& source, size_t& at) {
    const std::string& text = source.text;
    const size_t start = at;
    const bool byte = text[at] == 'b';
    at += byte ? 2 : 1;
    const char* what = byte ? "byte literal" : "char literal";
    auto fail = [&](const std::string& message) {
        source.fail("E0008", message, {start, std::min(at + 1, text.size())});
    };
    if (at >= text.size() || text[at] == '\n' || text[at] == '\r') {
        fail(std::string("unterminated ") + what);
    }
    if (text[at] == '\'') {
        fail(std::string("empty ") + what + "; it holds exactly one scalar");
    }
    uint32_t value = 0;
    bool escaped_scalar = false;
    bool hex_byte = false;
    if (text[at] == '\\') {
        if (++at >= text.size()) {
            fail(std::string("unterminated ") + what);
        }
        const char c = text[at++];
        if (c == 'n') {
            value = '\n';
        } else if (c == 'r') {
            value = '\r';
        } else if (c == 't') {
            value = '\t';
        } else if (c == '0') {
            value = 0;
        } else if (c == '\\' || c == '\'' || c == '"') {
            value = static_cast<unsigned char>(c);
        } else if (c == 'x' && byte) {
            // R6a.9g (D-C281): `b'\xNN'` names any byte, 0x00..=0xFF.
            const uint32_t high = at < text.size() ? hex_digit(text[at]) : 16;
            const uint32_t low = at + 1 < text.size() ? hex_digit(text[at + 1]) : 16;
            if (high == 16 || low == 16) {
                fail("a byte escape is \\x and exactly two hex digits");
            }
            value = high * 16 + low;
            hex_byte = true;
            at += 2;
        } else if (c == 'u') {
            escaped_scalar = true;
            if (at >= text.size() || text[at] != '{') {
                fail("Unicode escapes require \\u{HEX}");
            }
            ++at;
            size_t digits = 0;
            while (at < text.size() && text[at] != '}') {
                const uint32_t digit = hex_digit(text[at]);
                if (digit == 16 || ++digits > 6) {
                    fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
                }
                value = value * 16 + digit;
                ++at;
            }
            if (at >= text.size() || digits == 0) {
                fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
            }
            ++at;
            if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
                fail("Unicode escape is not a scalar value (surrogate or above 0x10FFFF)");
            }
        } else {
            fail(std::string("unknown escape in ") + what);
        }
    } else {
        const auto decoded =
            crux_utf8_decode(reinterpret_cast<const unsigned char*>(&text[at]), text.size() - at);
        if (decoded.width == 0) {
            fail(std::string(what) + " is not valid UTF-8");
        }
        value = decoded.value;
        at += decoded.width;
    }
    if (at >= text.size() || text[at] != '\'') {
        // AX (D-C250): `'a` followed by a non-quote reads as a Rust lifetime: name the Agni form.
        auto word = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_';
        };
        size_t end = at;
        while (end < text.size() && word(text[end])) {
            ++end;
        }
        if (!byte && !escaped_scalar && value < 0x80 && word(static_cast<char>(value)) &&
            (end >= text.size() || text[end] != '\'')) {
            const Span span{start, std::min(at + 1, text.size())};
            Diagnostic diagnostic{
                "E0008", "char literal holds exactly one scalar; use a text literal for more", span,
                source.locate(span)};
            diagnostic.related.push_back(
                {source.locate(span), "Agni has no lifetime parameters (`'a`); a returned borrow "
                                      "names its source with `from param` after the result type"});
            source.fail(std::move(diagnostic));
        }
        fail(std::string(what) + " holds exactly one scalar; use a text literal for more");
    }
    ++at;
    if (byte && !hex_byte && (value > 0x7f || escaped_scalar)) {
        source.fail("E0009", "byte literal must be ASCII (0..=0x7F); write other bytes as b'\\xNN'",
                    {start, at});
    }
    return value;
}

} // namespace crux
