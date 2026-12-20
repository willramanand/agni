#include "syntax/lexer.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/depth_limits.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/parser.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace crux {

using syntax_internal::alpha;
using syntax_internal::digit;
using syntax_internal::InterpolationScans;
using syntax_internal::lex_range;
using syntax_internal::scan_interpolated;

// L-7 slice 1 (D1065): `reflect` is contextual (only before `struct` / `c struct`), so the
// std module path `std::reflect` is a plain name.
bool reserved_word(std::string_view word) {
    static const std::set<std::string, std::less<>> reserved = {
        "fn",     "pub",   "module", "import",    "let",    "var",      "const",    "type",
        "if",     "else",  "while",  "for",       "return", "break",    "continue", "true",
        "false",  "null",  "as",     "mut",       "own",    "move",     "new",      "struct",
        "enum",   "match", "fails",  "try",       "defer",  "drop",     "unsafe",   "extern",
        "export", "async", "await",  "interface", "impl",   "distinct", "discard",  "static"};
    return reserved.contains(word);
}
bool valid_identifier(std::string_view word) {
    if (word.empty() || !alpha(word.front()) || reserved_word(word)) {
        return false;
    }
    return std::all_of(word.begin(), word.end(), [](char c) { return alpha(c) || digit(c); });
}

namespace syntax_internal {
// Extent of the raw literal `"""..."""` starting at `start` (history.md#string-format F0): from the
// opening run N to the next run of exactly N quotes (a longer run = E0007). decode_text checks
// the shape and the indentation rule.
static size_t scan_raw_text(Source& s, size_t start) {
    const size_t n = s.text.size();
    size_t i = start, quotes = 0;
    while (i < n && s.text[i] == '"') {
        ++i, ++quotes;
    }
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated raw text literal", {start, i});
        }
        if (s.text[i] != '"') {
            ++i;
            continue;
        }
        size_t run = 0;
        while (i < n && s.text[i] == '"') {
            ++i, ++run;
        }
        if (run > quotes) {
            s.fail("E0007", "a raw text literal closes with exactly as many quotes as it opens",
                   {i - run, i});
        }
        if (run == quotes) {
            return i;
        }
    }
}
// Extent of the one-line literal `"..."` starting at `start`.
static size_t scan_plain_text(Source& s, size_t start) {
    const size_t n = s.text.size();
    size_t i = start + 1;
    while (i < n && s.text[i] != '"') {
        if (s.text[i] == '\r' || s.text[i] == '\n') {
            s.fail("E0007", "a text literal cannot contain an unescaped newline", {start, i});
        }
        if (s.text[i] == '\\') {
            if (++i >= n) {
                break;
            }
            if (s.text[i] == '\r' || s.text[i] == '\n') {
                s.fail("E0007", "a text escape cannot continue across a newline", {start, i});
            }
        }
        ++i;
    }
    if (i == n) {
        s.fail("E0007", "unterminated text literal", {start, i});
    }
    return i + 1;
}
// Hole starting at its `{` (`at`): skips nested literals and brackets, splits at `,` / `:` at
// depth 0 (`::` never splits, D604), format text runs to the closing `}` (C#).
static InterpolationHole scan_hole(Source& s, size_t at, size_t nesting,
                                   InterpolationScans* scans) {
    const size_t n = s.text.size();
    InterpolationHole hole{at, std::string::npos, 0};
    size_t i = at + 1, depth = 0;
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated interpolation hole: expected '}'", {at, i});
        }
        const char c = s.text[i];
        if (s.text.compare(i, 2, "//") == 0) {
            // Comments inside a hole are trivia (C#): their braces and quotes do not count.
            while (i < n && s.text[i] != '\n') {
                ++i;
            }
        } else if (s.text.compare(i, 2, "/*") == 0) {
            const auto end = s.text.find("*/", i + 2);
            if (end == std::string::npos) {
                s.fail("E0006", "unterminated block comment", {i, n});
            }
            i = end + 2;
        } else if (c == '$' && s.text.compare(i, 2, "$\"") == 0) {
            i = scan_interpolated(s, i, nullptr, nesting + 1, scans);
        } else if (c == '"') {
            i = s.text.compare(i, 3, "\"\"\"") == 0 ? scan_raw_text(s, i) : scan_plain_text(s, i);
        } else if (c == '\'') {
            scan_char_literal(s, i);
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth, ++i;
        } else if ((c == ')' || c == ']') && depth > 0) {
            --depth, ++i;
        } else if (c == '}') {
            if (depth == 0) {
                hole.close = i;
                if (hole.split == std::string::npos) {
                    hole.split = i;
                }
                return hole;
            }
            --depth, ++i;
        } else if (c == ':' && s.text.compare(i, 2, "::") == 0) {
            i += 2;
        } else if (depth == 0 && c == ':') {
            if (hole.split == std::string::npos) {
                hole.split = i;
            }
            // Format text: no escapes, runs to the closing brace.
            while (i < n && s.text[i] != '}' && s.text[i] != '\n' && s.text[i] != '"') {
                ++i;
            }
            if (i >= n || s.text[i] != '}') {
                s.fail("E0007", "unterminated interpolation format: expected '}'", {at, i});
            }
        } else if (depth == 0 && c == ',' && hole.split == std::string::npos) {
            hole.split = i++;
        } else {
            ++i;
        }
    }
}
// Extent of `$"..."` / `$"""..."""` starting at its `$`; records each hole when `holes` is set.
// Text segments: `{{` / `}}` = literal braces, a lone `}` = E0007; escapes only in `$"..."`.
static size_t scan_interpolated_body(Source& s, size_t start, std::vector<InterpolationHole>* holes,
                                     size_t depth, InterpolationScans* scans) {
    // Holes nest literals (`$"{$"{...}"}"`): the scan recurses per level and the parser
    // re-scans each level, so the shared stack-derived nesting limit bounds both (E0002).
    if (const size_t limit = GetDepthLimits().nesting; depth > limit) {
        s.fail("E0002",
               "interpolated literal nesting exceeds the compiler's stack-derived limit of " +
                   std::to_string(limit) + " levels",
               {start, start + 2});
    }
    const size_t n = s.text.size();
    size_t i = start + 1, quotes = 0;
    while (i < n && s.text[i] == '"') {
        ++i, ++quotes;
    }
    if (quotes == 2) {
        return i; // `$""`: empty
    }
    const bool raw = quotes >= 3;
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated interpolated text literal", {start, i});
        }
        const char c = s.text[i];
        if (c == '"') {
            if (!raw) {
                return i + 1;
            }
            size_t run = 0;
            while (i < n && s.text[i] == '"') {
                ++i, ++run;
            }
            if (run > quotes) {
                s.fail("E0007", "a raw text literal closes with exactly as many quotes as it opens",
                       {i - run, i});
            }
            if (run == quotes) {
                return i;
            }
        } else if (!raw && (c == '\r' || c == '\n')) {
            s.fail("E0007", "a text literal cannot contain an unescaped newline", {start, i});
        } else if (!raw && c == '\\') {
            ++i;
            if (i >= n || s.text[i] == '\r' || s.text[i] == '\n') {
                s.fail("E0007", "a text escape cannot continue across a newline", {start, i});
            }
            if (s.text[i] == 'u' && s.text.compare(i, 2, "u{") == 0) {
                while (i < n && s.text[i] != '}' && s.text[i] != '"' && s.text[i] != '\n') {
                    ++i;
                }
            }
            ++i;
        } else if ((c == '{' || c == '}') && i + 1 < n && s.text[i + 1] == c) {
            i += 2;
        } else if (c == '}') {
            s.fail("E0007", "a literal '}' in an interpolated text literal is written '}}'",
                   {i, i + 1});
        } else if (c == '{') {
            const auto hole = scan_hole(s, i, depth, scans);
            if (holes) {
                holes->push_back(hole);
            }
            i = hole.close + 1;
        } else {
            ++i;
        }
    }
}
size_t scan_interpolated(Source& s, size_t start, std::vector<InterpolationHole>* holes,
                                size_t depth, InterpolationScans* scans) {
    if (!scans) {
        return scan_interpolated_body(s, start, holes, depth, nullptr);
    }
    if (const auto found = scans->find(start); found != scans->end()) {
        if (holes) {
            *holes = found->second.holes;
        }
        return found->second.end;
    }
    std::vector<InterpolationHole> own;
    const size_t end = scan_interpolated_body(s, start, &own, depth, scans);
    if (holes) {
        *holes = own;
    }
    scans->emplace(start, InterpolationScan{end, std::move(own)});
    return end;
}
std::vector<Token> lex_range(Source& s, size_t i, size_t n, std::vector<Trivia>* trivia,
                                    InterpolationScans* scans) {
    std::vector<Token> out;
    while (i < n) {
        char c = s.text[i];
        size_t start = i;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++i;
            while (i < n && (s.text[i] == ' ' || s.text[i] == '\t' || s.text[i] == '\r' ||
                             s.text[i] == '\n')) {
                ++i;
            }
            if (trivia) {
                trivia->push_back({Trivia::Whitespace, {start, i}});
            }
            continue;
        }
        if (s.text.compare(i, 2, "//") == 0) {
            while (i < n && s.text[i] != '\n') {
                ++i;
            }
            if (trivia) {
                trivia->push_back({Trivia::LineComment, {start, i}});
            }
            continue;
        }
        if (s.text.compare(i, 2, "/*") == 0) {
            i += 2;
            auto end = s.text.find("*/", i);
            if (end == std::string::npos) {
                s.fail("E0006", "unterminated block comment", {start, n});
            }
            i = end + 2;
            if (trivia) {
                trivia->push_back({Trivia::BlockComment, {start, i}});
            }
            continue;
        }
        Token::Kind kind = Token::Symbol;
        if (c == '$' && s.text.compare(i, 2, "$\"") == 0) {
            // Interpolated `$"..."` / `$"""..."""` (history.md#string-format F0): one Text token;
            // the parser splits it into text segments and hole expressions.
            kind = Token::Text;
            i = scan_interpolated(s, start, nullptr, 0, scans);
        } else if (s.text.compare(i, 3, "\"\"\"") == 0) {
            kind = Token::Text;
            i = scan_raw_text(s, start);
            decode_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == '"') {
            kind = Token::Text;
            i = scan_plain_text(s, start);
            decode_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if ((c == 'c' || c == 'w') && i + 1 < n && s.text[i + 1] == '"') {
            // R6a.9f (D-C262 / D-C270): `c"..."` / `w"..."` C string literals; plain escapes
            // only, no raw `c"""` form. One Text token whose text keeps the prefix.
            kind = Token::Text;
            if (s.text.compare(i + 1, 3, "\"\"\"") == 0) {
                s.fail("E0007", "a C string literal has no raw form; write c\"...\" with escapes",
                       {start, i + 4});
            }
            i = scan_plain_text(s, start + 1);
            decode_c_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == 'b' && i + 1 < n && s.text[i + 1] == '"') {
            // R6a.9g (D-C280): `b"..."` byte string, a static `Slice<u8>`; no raw form (D-C282).
            kind = Token::Text;
            if (s.text.compare(i + 1, 3, "\"\"\"") == 0) {
                s.fail("E0007",
                       "a byte string literal has no raw form; write b\"...\" with escapes",
                       {start, i + 4});
            }
            i = scan_plain_text(s, start + 1);
            decode_byte_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == '\'' || (c == 'b' && s.text.compare(i, 2, "b'") == 0)) {
            kind = Token::Char;
            scan_char_literal(s, i);
        } else if (alpha(c)) {
            kind = Token::Word;
            while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                ++i;
            }
        } else if (digit(c)) {
            kind = Token::Number;
            if (s.text.compare(i, 2, "0x") == 0 || s.text.compare(i, 2, "0b") == 0) {
                while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                    ++i;
                }
            } else {
                while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                    ++i;
                }
                // `0..=9`: a `.` followed by `.` starts a range operator, not a fraction.
                if (i < n && s.text[i] == '.' && (i + 1 >= n || s.text[i + 1] != '.')) {
                    kind = Token::FloatNumber;
                    ++i;
                    while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                        ++i;
                    }
                }
                if (i < n && (s.text[i] == 'e' || s.text[i] == 'E')) {
                    kind = Token::FloatNumber;
                    ++i;
                    if (i < n && (s.text[i] == '+' || s.text[i] == '-')) {
                        ++i;
                    }
                    while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                        ++i;
                    }
                }
                while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                    ++i;
                }
            }
        } else {
            static const std::vector<std::string> pairs = {
                "<<=", ">>=", "+%=", "-%=", "*%=", "::", "==", "!=",  "<=",  ">=",
                "&&",  "||",  "<<",  ">>",  "+%",  "-%", "*%", "+=",  "-=",  "*=",
                "/=",  "%=",  "&=",  "|=",  "^=",  "??", "=>", "...", "..=", ".."};
            bool found = false;
            for (const auto& op : pairs) {
                if (s.text.compare(i, op.size(), op) == 0) {
                    i += op.size();
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (std::string("{}();,:.+-*/%<>=!~&|^?[]@").find(c) == std::string::npos) {
                    s.fail(c == '"' ? "E0901" : "E0100",
                           c == '"' ? "text literals are not implemented in this scalar slice"
                                    : "unexpected source character",
                           {i, i + 1});
                }
                ++i;
            }
        }
        const size_t kept = scans && c == '$' && kind == Token::Text
                                ? (s.text.compare(start, 4, "$\"\"\"") == 0 ? 4 : 2)
                                : i - start;
        out.push_back({s.text.substr(start, kept), {start, i}, kind});
    }
    out.push_back({"<eof>", {i, i}, Token::End});
    return out;
}

} // namespace syntax_internal
std::vector<InterpolationHole> interpolation_holes(Source& s, size_t start) {
    std::vector<InterpolationHole> holes;
    InterpolationScans scans;
    scan_interpolated(s, start, &holes, 0, &scans);
    return holes;
}
std::vector<Token> lex_interpolation_hole(Source& s, size_t from, size_t to) {
    InterpolationScans scans;
    return lex_range(s, from, to, nullptr, &scans);
}
std::vector<Token> lex(Source& s, std::vector<Trivia>* trivia) {
    size_t i = 0;
    if (s.text.starts_with("\xef\xbb\xbf")) {
        i = 3;
        if (trivia) {
            trivia->push_back({Trivia::ByteOrderMark, {0, i}});
        }
    }
    if (!trivia) {
        return lex_range(s, i, s.text.size(), nullptr);
    }
    return lex_range(s, i, s.text.size(), trivia);
}
std::optional<std::vector<Token>> lex_skipping(Source& s, const std::vector<Span>& skips) {
    size_t i = s.text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    std::vector<Token> out;
    for (const auto& skip : skips) {
        if (skip.start < i || skip.end <= skip.start || skip.end > s.text.size() ||
            s.text[skip.start] != '{' || s.text[skip.end - 1] != '}') {
            return std::nullopt;
        }
        auto part = lex_range(s, i, skip.start, nullptr);
        // The End token sits where the scan stopped: past the span start means a comment or a
        // literal ran across it.
        if (part.back().span.start != skip.start) {
            return std::nullopt;
        }
        part.pop_back();
        if (out.empty()) {
            out = std::move(part);
        } else {
            out.insert(out.end(), std::make_move_iterator(part.begin()),
                       std::make_move_iterator(part.end()));
        }
        out.push_back({std::string(lazy_body_text), skip, Token::Symbol});
        i = skip.end;
    }
    auto rest = lex_range(s, i, s.text.size(), nullptr);
    out.insert(out.end(), std::make_move_iterator(rest.begin()),
               std::make_move_iterator(rest.end()));
    return out;
}

} // namespace crux
