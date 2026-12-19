// Optional project lints for `agni check --lint` and the editor.
// W0920 (D-C219): counting C-style `for` that `for (i in a..b)` says the same way.
// W0921 (D935): redundant `x as T` cast.
// W0922 (D1105): unused explicit `import`.
// W0923-W0929: bad-practice and receiver-view lints suppressed by intentionality comments/docs.

#include "lint/lint.h"

#include "borrow_results.hpp"
#include "language/capabilities.h"
#include "capability_graph.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "language/lang_items.h"
#include "lint_policy.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/return_move.h"
#include "model/type.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "modules/source_plan.h"
#include "platform/environment.h"
#include "sema/check_program.h"
#include "sema/receiver_view.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/token.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
namespace diagnostic_rules {
inline constexpr Rule redundant_conversion{"W0921", "proven", "redundant_conversion"};
inline constexpr Rule unused_private_declaration{"W0927", "conservative",
                                                 "unused_private_declaration"};
inline constexpr Rule unexplained_error_discard{"W0928", "conservative",
                                                "unexplained_error_discard"};
} // namespace diagnostic_rules
namespace {

bool word_byte(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

char lower_ascii(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::string to_lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(lower_ascii(c));
    }
    return out;
}

std::string_view text_of(const Source& source, Span span) {
    if (span.end > source.text.size() || span.start >= span.end) {
        return {};
    }
    return std::string_view{source.text}.substr(span.start, span.end - span.start);
}

struct SourceIndex {
    SourceIndex() = default;
    SourceIndex(const SourceIndex&) = delete;
    SourceIndex& operator=(const SourceIndex&) = delete;
    SourceIndex(SourceIndex&&) = delete;
    SourceIndex& operator=(SourceIndex&&) = delete;
    ~SourceIndex() = default;
    bool structured = false;
    std::vector<Span> comments;
    std::unordered_map<std::string_view, std::vector<Span>> code_words;
};

size_t skip_quoted_literal(std::string_view text, size_t pos, char quote) {
    const size_t n = text.size();
    ++pos;
    while (pos < n) {
        if (text[pos] == '\\' && pos + 1 < n) {
            pos += 2;
            continue;
        }
        if (text[pos] == quote) {
            return pos + 1;
        }
        ++pos;
    }
    return n;
}

// Reuse the parser's bounded interpolation scanner. Literal text and format
// specifiers cannot reference an item, but expressions inside holes can.
size_t index_interpolation(Source& source, SourceIndex& index, size_t start) {
    const auto holes = interpolation_holes(source, start);
    for (const auto& hole : holes) {
        for (const auto& token : lex_interpolation_hole(source, hole.open + 1, hole.split)) {
            if (token.kind == Token::Word) {
                index.code_words[text_of(source, token.span)].push_back(token.span);
            } else if (token.kind == Token::Text && token.text.starts_with('$')) {
                index_interpolation(source, index, token.span.start);
            }
        }
    }
    return holes.empty() ? start + 2 : holes.back().close + 1;
}

void scan_source(Source& source, SourceIndex& index) {
    const std::string_view text = source.text;
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
            const size_t start = i;
            i += 2;
            while (i < n && text[i] != '\n') {
                ++i;
            }
            index.comments.push_back({start, i});
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
            const size_t start = i;
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < n) ? i + 2 : n;
            index.comments.push_back({start, i});
            continue;
        }
        // Raw strings may contain entire comment lines. For interpolations, start the
        // closing-quote search after the last hole, whose expression can itself quote text.
        if (text[i] == '"' || text.substr(i, 2) == "$\"") {
            const size_t opener = i + (text[i] == '$' ? 1u : 0u);
            const size_t after = opener == i ? opener + 1 : index_interpolation(source, index, i);
            if (text.substr(opener, 3) == "\"\"\"") {
                size_t end = opener + 3;
                while (end < n && text[end] == '"') {
                    ++end;
                }
                const auto quotes = text.substr(opener, end - opener);
                const auto closing = text.find(quotes, std::max(after, end));
                i = closing == std::string_view::npos ? n : closing + quotes.size();
            } else {
                i = skip_quoted_literal(text, after - 1, '"');
            }
            continue;
        }
        if (text[i] == '\'') {
            i = skip_quoted_literal(text, i, text[i]);
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < n && word_byte(text[i])) {
                ++i;
            }
            index.code_words[text.substr(start, i - start)].push_back({start, i});
            continue;
        }
        ++i;
    }
}

size_t line_start_of(std::string_view text, size_t offset) {
    if (offset > text.size()) {
        offset = text.size();
    }
    if (offset == 0) {
        return 0;
    }
    const size_t nl = text.rfind('\n', offset - 1);
    return nl == std::string_view::npos ? 0 : nl + 1;
}

size_t line_end_of(std::string_view text, size_t offset) {
    if (offset >= text.size()) {
        return text.size();
    }
    const size_t nl = text.find('\n', offset);
    return nl == std::string_view::npos ? text.size() : nl;
}

bool only_ws_or_statement_delim(std::string_view slice) {
    for (const char c : slice) {
        if (c != ' ' && c != '\t' && c != '\r' && c != ';' && c != ',' && c != ')' && c != '}') {
            return false;
        }
    }
    return true;
}

bool line_is_blank(std::string_view line) {
    for (const char c : line) {
        if (c != ' ' && c != '\t' && c != '\r') {
            return false;
        }
    }
    return true;
}

void collect_comments_overlapping(const SourceIndex& index, Span range, std::vector<Span>& out) {
    if (range.start >= range.end) {
        return;
    }
    for (const auto& c : index.comments) {
        if (c.end <= range.start) {
            continue;
        }
        if (c.start >= range.end) {
            break;
        }
        out.push_back(c);
    }
}

bool contains_word_prefix(std::string_view lower_text, std::string_view needle) {
    if (needle.empty()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = lower_text.find(needle, pos)) != std::string_view::npos) {
        if (pos == 0 || !word_byte(lower_text[pos - 1])) {
            return true;
        }
        ++pos;
    }
    return false;
}

std::string_view strip_space(std::string_view text) {
    const size_t begin = text.find_first_not_of(" \t\r");
    if (begin == std::string_view::npos) {
        return {};
    }
    return text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1);
}

bool is_lint_directive(std::string_view comment) {
    return comment.starts_with("//") && strip_space(comment.substr(2)).starts_with("agni:allow");
}

bool comment_allows(std::string_view raw_comment, std::string_view lower_code,
                    std::string_view rule_name,
                    std::initializer_list<std::string_view> extra_keywords) {
    const std::string lower = to_lower_ascii(raw_comment);
    const std::string allow_code = "allow(" + std::string(lower_code) + ")";
    const std::string allow_rule = "allow(" + std::string(rule_name) + ")";
    if (lower.find(allow_code) != std::string::npos ||
        lower.find(allow_rule) != std::string::npos ||
        lower.find("allow(all)") != std::string::npos || contains_word_prefix(lower, "nolint") ||
        lower.find("lint:ignore") != std::string::npos ||
        lower.find("agni:allow") != std::string::npos ||
        lower.find("crux:allow") != std::string::npos) {
        return true;
    }
    static constexpr std::string_view kGeneralMarkers[] = {
        "intentional", "deliberate", "by design", "on purpose", "expected",
    };
    for (const auto marker : kGeneralMarkers) {
        if (contains_word_prefix(lower, marker)) {
            return true;
        }
    }
    for (const auto kw : extra_keywords) {
        if (contains_word_prefix(lower, kw)) {
            return true;
        }
    }
    return false;
}

enum class CommentScope { Full, Arm, Outer };

bool has_intentional_comment(const Source& source, const SourceIndex& index, Span target,
                             std::string_view code, std::string_view rule_name,
                             std::initializer_list<std::string_view> extra_keywords,
                             Span doc_span = {}, CommentScope scope = CommentScope::Full) {
    const bool outer_only = scope == CommentScope::Outer;
    const bool arm_only = scope == CommentScope::Arm;
    const std::string_view text = source.text;
    const std::string lower_code = to_lower_ascii(code);
    if (doc_span.end <= text.size() && doc_span.start < doc_span.end) {
        if (comment_allows(text.substr(doc_span.start, doc_span.end - doc_span.start), lower_code,
                           rule_name, extra_keywords)) {
            return true;
        }
    }
    if (target.start >= target.end || target.end > text.size()) {
        return false;
    }

    std::vector<Span> candidate_comments;
    const size_t ls = line_start_of(text, target.start);
    const size_t first_le = line_end_of(text, target.start);
    const size_t end_le = line_end_of(text, target.end);

    // 1. Same-line leading comments (`/* unused */ x: i32`) and comments inside `target`.
    collect_comments_overlapping(
        index, {arm_only ? target.start : ls, outer_only ? target.start : target.end},
        candidate_comments);
    // 2. Trailing comment on the first line of `target` (e.g. multi-line `fn unused() { // keep`).
    if (!outer_only && !arm_only) {
        collect_comments_overlapping(index, {target.start, first_le}, candidate_comments);
    }
    // 3. Trailing comment after `target.end` on its ending line (`let x = 1; // keep`).
    for (const auto& c : index.comments) {
        if (c.start < target.end) {
            continue;
        }
        if (c.start > end_le) {
            break;
        }
        if (only_ws_or_statement_delim(text.substr(target.end, c.start - target.end))) {
            candidate_comments.push_back(c);
        }
    }

    // 4. Contiguous comment lines (or `@attr` lines directly beneath comments) above
    // `target.start`.
    size_t cursor = arm_only && !line_is_blank(text.substr(ls, target.start - ls)) ? 0 : ls;
    while (cursor > 0) {
        const size_t prev_end = cursor - 1;
        const size_t prev_start = line_start_of(text, prev_end);
        const std::string_view line = text.substr(prev_start, prev_end - prev_start);
        if (line_is_blank(line)) {
            break;
        }
        size_t non_ws = 0;
        while (non_ws < line.size() && (line[non_ws] == ' ' || line[non_ws] == '\t')) {
            ++non_ws;
        }
        if (non_ws < line.size() && line[non_ws] == '@') {
            cursor = prev_start;
            continue;
        }
        std::vector<Span> on_line;
        collect_comments_overlapping(index, {prev_start, prev_end}, on_line);
        if (on_line.empty()) {
            break;
        }
        // Only treat the line as a pure comment line when nothing precedes the first comment except
        // ws.
        bool code_before_comment = false;
        const size_t first_c = on_line.front().start;
        if (first_c > prev_start) {
            code_before_comment = !line_is_blank(text.substr(prev_start, first_c - prev_start));
        }
        if (code_before_comment) {
            break;
        }
        candidate_comments.insert(candidate_comments.end(), on_line.begin(), on_line.end());
        cursor = prev_start;
    }

    for (const auto& c : candidate_comments) {
        if (c.end <= text.size() && c.start < c.end &&
            !(index.structured && is_lint_directive(text_of(source, c))) &&
            comment_allows(text.substr(c.start, c.end - c.start), lower_code, rule_name,
                           extra_keywords)) {
            return true;
        }
    }
    return false;
}

Span find_ident_span(const Source& source, Span range, std::string_view name) {
    if (name.empty() || range.end > source.text.size() || range.start >= range.end) {
        return range;
    }
    const std::string_view text = source.text;
    size_t i = range.start;
    while (i < range.end) {
        if (text[i] == '/' && i + 1 < range.end && text[i + 1] == '/') {
            i += 2;
            while (i < range.end && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < range.end && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < range.end && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < range.end) ? i + 2 : range.end;
            continue;
        }
        if (text[i] == '\'') {
            i = std::min(skip_quoted_literal(text, i, text[i]), range.end);
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < range.end && word_byte(text[i])) {
                ++i;
            }
            if (text.substr(start, i - start) == name) {
                return {start, i};
            }
            continue;
        }
        ++i;
    }
    return range;
}

Span find_decl_name_span(const Source& source, Span range, std::string_view decl_name,
                         std::string_view kw) {
    std::string_view short_name = decl_name;
    if (const size_t dot = decl_name.rfind('.'); dot != std::string_view::npos) {
        short_name = decl_name.substr(dot + 1);
    }
    Span search = range;
    if (!kw.empty() && range.end <= source.text.size() && range.start < range.end) {
        const Span kw_span = find_ident_span(source, range, kw);
        if (kw_span.end < range.end && kw_span.end - kw_span.start == kw.size()) {
            search.start = kw_span.end;
        }
    }
    // For methods `fn [q::]Type<T>.name`, advance past `.` if one appears before `(`.
    if (decl_name.find('.') != std::string_view::npos && search.end <= source.text.size()) {
        const std::string_view slice = source.text;
        for (size_t i = search.start; i < search.end && slice[i] != '(' && slice[i] != '{'; ++i) {
            if (slice[i] == '.') {
                search.start = i + 1;
                break;
            }
        }
    }
    return find_ident_span(source, search, short_name);
}

bool contains_as_keyword(std::string_view text) {
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        if (text[i] == '\'') {
            i = skip_quoted_literal(text, i, text[i]);
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
            i += 2;
            while (i < n && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < n && word_byte(text[i])) {
                ++i;
            }
            if (text.substr(start, i - start) == "as") {
                return true;
            }
            continue;
        }
        ++i;
    }
    return false;
}

bool integer_fits(Wide value, int bits, bool is_signed) {
    if (bits <= 0 || bits > 128) {
        return false;
    }
    if (!is_signed) {
        if (value < Wide{0}) {
            return false;
        }
        const Wide max_u = (Wide{1} << bits) - Wide{1};
        return value <= max_u;
    }
    const Wide half = Wide{1} << (bits - 1);
    return value >= -half && value <= half - Wide{1};
}

bool is_std_math_int_clamp(const Expr& expr) {
    if ((expr.kind != Expr::Call && expr.kind != Expr::MethodCall) || !expr.type.integer() ||
        expr.args.size() != 3 || !expr.args[0] || !expr.args[1] || !expr.args[2]) {
        return false;
    }
    const std::string_view type_name = expr.type.name.str();
    const std::string expected_link = "crux_fn_std.math$" + std::string(type_name) + ".clamp";
    if (expr.link_name == expected_link) {
        return true;
    }
    if (!expr.link_name.empty()) {
        return false;
    }
    return expr.text == "clamp" || expr.text == (std::string(type_name) + ".clamp") ||
           expr.text.ends_with("." + std::string(type_name) + ".clamp");
}

bool expr_is_nonneg(const Expr& expr, int depth = 0) {
    if (depth > 16) {
        return false;
    }
    if (expr.constant) {
        return *expr.constant >= Wide{0};
    }
    if (expr.type.integer() && !expr.type.signed_int()) {
        return true;
    }
    if (is_std_math_int_clamp(expr) && expr.args[1]->constant && expr.args[2]->constant &&
        *expr.args[1]->constant >= Wide{0} && *expr.args[1]->constant <= *expr.args[2]->constant) {
        return true;
    }
    if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
        const Type& inner = expr.args[0]->type;
        if (inner.integer() && !inner.signed_int() && expr.type.integer() &&
            expr.type.bits() > inner.bits()) {
            return true;
        }
    }
    if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] && expr.args[1]) {
        if (expr.text == "&") {
            return (expr.args[0]->constant && *expr.args[0]->constant >= Wide{0}) ||
                   (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0});
        }
        if (expr.text == "|") {
            return expr_is_nonneg(*expr.args[0], depth + 1) &&
                   expr_is_nonneg(*expr.args[1], depth + 1);
        }
    }
    return false;
}

// Bound nonnegative arithmetic against the target before doing it. This
// catches byte/digit assembly and bit offsets without assuming wrapping
// arithmetic or evaluating an unbounded product in Wide.
std::optional<Wide> unsigned_limit(const Expr& e, Wide cap, int depth) {
    if (depth > 16 || !e.type.integer() || e.type.signed_int()) {
        return std::nullopt;
    }
    if (e.constant) {
        return *e.constant >= 0 && *e.constant <= cap ? std::optional<Wide>{*e.constant}
                                                      : std::nullopt;
    }
    if (e.kind != Expr::Binary || !e.link_name.empty() || e.args.size() != 2) {
        return std::nullopt;
    }
    const auto& right = *e.args[1];
    if (right.constant && *right.constant >= 0 && (e.text == "%" || e.text == "&")) {
        const Wide bound = *right.constant - (e.text == "%" ? 1 : 0);
        if (bound >= 0 && bound <= cap) {
            return bound;
        }
    }
    if (e.text == "+" || e.text == "*") {
        const auto lhs = unsigned_limit(*e.args[0], cap, depth + 1);
        const auto rhs = unsigned_limit(right, cap, depth + 1);
        if (lhs && rhs) {
            if (e.text == "+" && *lhs <= cap - *rhs) {
                return *lhs + *rhs;
            }
            if (e.text == "*" && (*rhs == 0 || *lhs <= cap / *rhs)) {
                return *lhs * *rhs;
            }
        }
    }
    return std::nullopt;
}

bool expr_fits_integer(const Expr& expr, int dst_bits, bool dst_signed, int depth = 0) {
    if (depth > 16 || dst_bits <= 0 || dst_bits > 128) {
        return false;
    }
    if (expr.constant) {
        return integer_fits(*expr.constant, dst_bits, dst_signed);
    }
    if (expr.kind == Expr::Binary && (expr.text == "+" || expr.text == "*") &&
        unsigned_limit(expr, (Wide{1} << (dst_bits - (dst_signed ? 1 : 0))) - 1, depth)) {
        return true;
    }
    if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
        const Type& inner = expr.args[0]->type;
        if (inner.integer() && expr.type.integer() && expr.type.bits() >= inner.bits() &&
            (inner.signed_int() == expr.type.signed_int() ||
             (!inner.signed_int() && expr.type.bits() > inner.bits()))) {
            if (expr_fits_integer(*expr.args[0], dst_bits, dst_signed, depth + 1)) {
                return true;
            }
        }
    }
    if (is_std_math_int_clamp(expr) && expr.args[1]->constant && expr.args[2]->constant &&
        *expr.args[1]->constant <= *expr.args[2]->constant &&
        integer_fits(*expr.args[1]->constant, dst_bits, dst_signed) &&
        integer_fits(*expr.args[2]->constant, dst_bits, dst_signed)) {
        return true;
    }
    if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] && expr.args[1]) {
        if (expr.text == "&") {
            if ((expr.args[0]->constant && *expr.args[0]->constant >= Wide{0} &&
                 integer_fits(*expr.args[0]->constant, dst_bits, dst_signed)) ||
                (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0} &&
                 integer_fits(*expr.args[1]->constant, dst_bits, dst_signed))) {
                return true;
            }
        } else if (expr.text == "|") {
            return expr_is_nonneg(*expr.args[0]) && expr_is_nonneg(*expr.args[1]) &&
                   expr_fits_integer(*expr.args[0], dst_bits, dst_signed, depth + 1) &&
                   expr_fits_integer(*expr.args[1], dst_bits, dst_signed, depth + 1);
        } else if (expr.text == ">>") {
            const Type& lhs = expr.args[0]->type;
            if (lhs.integer() && !lhs.signed_int() && lhs.bits() > 0 && expr.args[1]->constant &&
                *expr.args[1]->constant >= Wide{0}) {
                const int src_bits = lhs.bits();
                const int sh = (*expr.args[1]->constant >= Wide{src_bits})
                                   ? src_bits
                                   : static_cast<int>(*expr.args[1]->constant);
                const int rem = src_bits - sh;
                return dst_signed ? (rem < dst_bits) : (rem <= dst_bits);
            }
        } else if (expr.text == "%") {
            const Type& lhs = expr.args[0]->type;
            if (lhs.integer() && !lhs.signed_int() && expr.args[1]->constant &&
                *expr.args[1]->constant > Wide{0}) {
                return integer_fits(*expr.args[1]->constant - Wide{1}, dst_bits, dst_signed);
            }
        }
    }
    if (depth > 0 && expr.type.integer()) {
        const bool src_signed = expr.type.signed_int();
        const int src_bits = expr.type.bits();
        if (src_bits > 0 && ((src_signed == dst_signed && src_bits <= dst_bits) ||
                             (!src_signed && dst_signed && src_bits < dst_bits))) {
            return true;
        }
    }
    return false;
}

// Carry only predicates on resolved scalar locals. These facts are lint evidence,
// never instructions to elide a runtime check. Bounds use Wide so +/-1 at a
// 128-bit endpoint cannot overflow. An unknown expression leaves the warning.
struct IntegerInterval {
    Wide low;
    Wide high;

    void narrow(const Expr& test, bool truth, int symbol, int depth = 0) {
        if (depth >= 16 || test.kind != Expr::Binary || test.args.size() != 2) {
            return;
        }
        const Expr* name = test.args[0].get();
        const Expr* limit = test.args[1].get();
        std::string_view op = test.text;
        if (op == (truth ? "&&" : "||")) {
            narrow(*name, truth, symbol, depth + 1);
            narrow(*limit, truth, symbol, depth + 1);
            return;
        }
        const bool reversed = static_cast<bool>(name->constant);
        if (reversed) {
            std::swap(name, limit);
        }
        if (name->kind != Expr::Name || name->symbol != symbol || !limit->constant ||
            !limit->type.integer() || !name->type.integer() ||
            !integer_fits(*limit->constant, name->type.bits(), name->type.signed_int())) {
            return;
        }
        const Wide value = *limit->constant;
        if ((op == "==" && truth) || (op == "!=" && !truth)) {
            low = std::max(low, value);
            high = std::min(high, value);
        } else if (op == "<" || op == "<=" || op == ">" || op == ">=") {
            const bool less = (op.front() == '<') != reversed;
            const bool strict = (op.size() == 1) == truth;
            if (less == truth) {
                high = std::min(high, value - (strict ? 1 : 0));
            } else {
                low = std::max(low, value + (strict ? 1 : 0));
            }
        }
    }
};

// A guard can establish facts only when both operands are read without calls,
// user-defined operators or stores. Dropping evidence is always conservative.
bool plain_guard(const Expr* e, int depth = 0) {
    if (!e || depth >= 16) {
        return false;
    }
    // A resolved scalar constant can carry a link name. Its checked value
    // is as precise as a literal. Still exclude overloaded operators.
    if (e->kind == Expr::Name && e->constant) {
        return e->type.integer();
    }
    if (!e->link_name.empty()) {
        return false;
    }
    if (e->kind == Expr::Name || e->constant) {
        return e->type.integer();
    }
    if (e->kind == Expr::Cast && e->type.integer() && e->args.size() == 1) {
        return plain_guard(e->args.front().get(), depth + 1);
    }
    if (e->kind != Expr::Binary || e->args.size() != 2) {
        return false;
    }
    const std::string_view op = e->text;
    // Built-in integer arithmetic can share a condition with a proven bound.
    // IntegerInterval only infers facts from direct name/literal comparisons.
    return (op == "||" || op == "&&" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
            op == "==" || op == "!=" ||
            (e->type.integer() &&
             (op == "+" || op == "-" || op == "*" || op == "/" || op == "%"))) &&
           plain_guard(e->args[0].get(), depth + 1) && plain_guard(e->args[1].get(), depth + 1);
}

// A fact about an immutable scalar is valid throughout its lexical scope.
// Mutable names are retained only until a possible write or escape.
bool immutable_guard(const Expr& test) {
    if (test.kind == Expr::Name && !test.constant) {
        return !test.mutable_place && test.symbol >= 0;
    }
    return test.constant || std::all_of(test.args.begin(), test.args.end(), [](const auto& arg) {
               return arg && immutable_guard(*arg);
           });
}

// A checked range binds an immutable copy of the counter on each iteration.
// Resolve the synthetic start and stop by symbol, since literal ranges can
// evaluate the upper bound first. Never infer these bounds for a mutable copy.
struct RangeBounds {
    const RangeBounds* outer = nullptr;
    int symbol = -1;
    const Expr* lower = nullptr;
    const Expr* upper = nullptr;
    bool inclusive = false;

    bool read(const Stmt& range) {
        if (!range.range_for || range.statements.size() < 3) {
            return false;
        }
        const auto& loop = *range.statements.back();
        const auto* test = loop.condition.get();
        // Inclusive ranges stop via a synthetic flag before the last increment.
        if (test && test->kind == Expr::Binary && test->text == "&&" && test->args.size() == 2) {
            test = test->args[1].get();
        }
        if (loop.kind != Stmt::For || !loop.body || loop.body->statements.empty() || !test ||
            test->kind != Expr::Binary || (test->text != "<" && test->text != "<=") ||
            test->args.size() != 2 || test->args[0]->kind != Expr::Name ||
            test->args[1]->kind != Expr::Name || !test->link_name.empty()) {
            return false;
        }
        const auto& binding = *loop.body->statements.front();
        if (binding.kind != Stmt::Binding || binding.mutable_binding || binding.symbol < 0 ||
            !binding.type.integer() || !binding.expr || binding.expr->kind != Expr::Name ||
            binding.expr->symbol != test->args[0]->symbol) {
            return false;
        }
        symbol = binding.symbol;
        inclusive = test->text == "<=";
        for (size_t i = 0; i < 2; ++i) {
            const auto& bound = *range.statements[i];
            if (bound.kind != Stmt::Binding || !bound.expr || !bound.expr->constant ||
                bound.type != binding.type || !bound.expr->type.integer()) {
                continue;
            }
            if (bound.symbol == test->args[0]->symbol) {
                lower = bound.expr.get();
            } else if (bound.symbol == test->args[1]->symbol) {
                upper = bound.expr.get();
            }
        }
        return lower || upper;
    }
};

struct IntegerGuards {
    const RangeBounds* ranges = nullptr;
    struct Predicate {
        const Expr* condition;
        bool truth;
        bool immutable;
    };
    // Bound both storage and inference cost even for very long chains of guards.
    std::array<Predicate, 8> predicates{};
    size_t size = 0;

    void add(const Expr& condition, bool truth) {
        // IntegerInterval represents one contiguous range. Excluding one value
        // or taking a disjunction provides no interval refinement. In particular,
        // failed equality tests in a dispatch chain must not crowd out inner bounds.
        const std::string_view op = condition.text;
        if (condition.kind != Expr::Binary || op == (truth ? "!=" : "==") ||
            op == (truth ? "||" : "&&")) {
            return;
        }
        if (size < predicates.size()) {
            predicates[size++] = {&condition, truth, immutable_guard(condition)};
        }
    }

    void invalidate_writable() {
        size_t kept = 0;
        for (size_t i = 0; i < size; ++i) {
            if (predicates[i].immutable) {
                predicates[kept++] = predicates[i];
            }
        }
        size = kept;
    }

    bool fits(const Expr& value, const Type& dst) const {
        if ((!ranges && size == 0) || value.kind != Expr::Name || value.symbol < 0 ||
            !value.type.integer() || !dst.integer()) {
            return false;
        }
        const int width = value.type.bits();
        if (width < 1 || width > 128) {
            return false;
        }
        const bool sign = value.type.signed_int();
        const Wide boundary = Wide{1} << (width - (sign ? 1 : 0));
        IntegerInterval interval{sign ? -boundary : Wide{0}, boundary - 1};
        for (auto* range = ranges; range; range = range->outer) {
            if (range->symbol != value.symbol) {
                continue;
            }
            if (range->lower) {
                interval.low = *range->lower->constant;
            }
            if (range->upper) {
                interval.high = *range->upper->constant - (range->inclusive ? 0 : 1);
            }
            break;
        }
        for (size_t i = 0; i < size; ++i) {
            interval.narrow(*predicates[i].condition, predicates[i].truth, value.symbol);
        }
        return interval.low <= interval.high &&
               integer_fits(interval.low, dst.bits(), dst.signed_int()) &&
               integer_fits(interval.high, dst.bits(), dst.signed_int());
    }
};

struct LocalUse {
    size_t last = 0;
    bool needs_mutability = false;
};
struct LocalUses {
    std::unordered_map<int, LocalUse> symbols;
    bool track_mutations = false;

    bool contains(int symbol) const {
        return symbols.contains(symbol);
    }
    const LocalUse* lookup(int symbol) const {
        const auto it = symbols.find(symbol);
        return it == symbols.end() ? nullptr : &it->second;
    }
};
void collect_used_symbols_expr(const Expr* e, LocalUses& used);

void collect_used_symbols_stmt(const Stmt* st, LocalUses& used) {
    if (!st) {
        return;
    }
    if (used.track_mutations && st->kind == Stmt::Assign && st->place &&
        st->place->kind == Expr::Name && st->place->symbol >= 0) {
        used.symbols[st->place->symbol].needs_mutability = true;
    }
    collect_used_symbols_expr(st->expr.get(), used);
    collect_used_symbols_expr(st->condition.get(), used);
    collect_used_symbols_expr(st->place.get(), used);
    collect_used_symbols_stmt(st->init.get(), used);
    collect_used_symbols_stmt(st->increment.get(), used);
    collect_used_symbols_stmt(st->body.get(), used);
    collect_used_symbols_stmt(st->otherwise.get(), used);
    for (const auto& s : st->statements) {
        collect_used_symbols_stmt(s.get(), used);
    }
}

void collect_used_symbols_expr(const Expr* e, LocalUses& used) {
    if (!e) {
        return;
    }
    if (e->kind == Expr::Name && e->symbol >= 0) {
        auto& last = used.symbols[e->symbol].last;
        last = std::max(last, e->span.end);
    }
    if (used.track_mutations &&
        (e->kind == Expr::Borrow || e->kind == Expr::RawAddress || e->kind == Expr::MethodCall) &&
        !e->args.empty()) {
        const auto& place = *e->args.front();
        if (place.kind == Expr::Name && place.symbol >= 0) {
            used.symbols[place.symbol].needs_mutability = true;
        }
    }
    if (e->count) {
        collect_used_symbols_expr(e->count.get(), used);
    }
    for (const auto& a : e->args) {
        collect_used_symbols_expr(a.get(), used);
    }
    for (const auto& arm : e->arms) {
        collect_used_symbols_expr(arm->guard.get(), used);
        collect_used_symbols_expr(arm->expr.get(), used);
        collect_used_symbols_stmt(arm->body.get(), used);
    }
}

// A block under `@target::..` / `@build::..` conditions: the parser starts its span at the
// `@`. Target selection keeps an active one as a plain Block, so the source is the only mark.
bool condition_gated_block(const Source& source, const Stmt& st) {
    return st.kind == Stmt::Block && st.span.start < source.text.size() &&
           source.text[st.span.start] == '@';
}

// Whether `st` diverges on every target: a gated block's `return` holds on this target
// only, so the code after it still runs on the others (no W0926 there).
bool stmt_terminates(const Source& source, const Stmt& st) {
    switch (st.kind) {
    case Stmt::Return:
    case Stmt::Break:
    case Stmt::Continue:
        return true;
    case Stmt::Block:
        if (st.range_for || st.for_in || condition_gated_block(source, st)) {
            return false;
        }
        return std::ranges::any_of(st.statements, [&](const S& inner) {
            return inner && stmt_terminates(source, *inner);
        });
    case Stmt::If:
        return st.body && st.otherwise && stmt_terminates(source, *st.body) &&
               stmt_terminates(source, *st.otherwise);
    case Stmt::Expression:
    case Stmt::Discard:
    case Stmt::Binding:
    case Stmt::Assign:
    case Stmt::Match:
        return st.expr && st.expr->terminates;
    default:
        return false;
    }
}

void add_pattern_binding_spans(const Source& source, const MatchArm& arm, std::string_view name,
                               Span& out_span) {
    // Pattern bindings lie between `arm.span.start` and `=>` inside `arm.span`.
    Span search = arm.span;
    if (search.end <= source.text.size() && search.start < search.end) {
        const std::string_view text = source.text;
        const size_t arrow = text.find("=>", search.start);
        if (arrow != std::string_view::npos && arrow < search.end) {
            search.end = arrow;
        }
    }
    out_span = find_ident_span(source, search, name);
}

bool literal_bound(const Expr& e) {
    if (e.kind == Expr::Unary && e.text == "-" && e.args.size() == 1) {
        return literal_bound(*e.args[0]);
    }
    return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else nullptr.
const Expr* root_name(const Expr* e) {
    while (e) {
        if (e->kind == Expr::Name) {
            return e;
        }
        if ((e->kind == Expr::Member || e->kind == Expr::Dereference || e->kind == Expr::Borrow ||
             e->kind == Expr::Index || e->kind == Expr::Length || e->kind == Expr::PlaceValue) &&
            !e->args.empty()) {
            e = e->args[0].get();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

// The local a non-literal simple bound reads (`n`, `s.n`, `xs.len()`, `b.len()`), else nullptr.
// A len call is rooted at its first argument, not at the call itself.
const Expr* bound_root(const Expr& e) {
    if (e.kind == Expr::Name || e.kind == Expr::Member) {
        return root_name(&e);
    }
    const bool len = e.kind == Expr::Length ||
                     ((e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
                      (e.text == "len" || e.text.ends_with(".len")) && e.args.size() == 1);
    return len && !e.args.empty() ? root_name(e.args[0].get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a local / field
// read, or a `len()` of one. Returns the root local name ("" for a literal), nullopt otherwise.
std::optional<std::string> simple_bound(const Expr& e) {
    if (literal_bound(e)) {
        return std::string{};
    }
    const auto* root = bound_root(e);
    return root ? std::optional<std::string>{root->text} : std::nullopt;
}

// Locals the body may change: assigned places, `&mut` borrows, method receivers.
struct Touched {
    std::vector<std::string> names;
    bool calls = false; // any call: an aliased bound (`&mut`, pointer) may change through it
    void add(const Expr* place) {
        if (const auto* root = root_name(place)) {
            names.push_back(root->text);
        }
    }
    bool has(std::string_view name) const {
        for (const auto& n : names) {
            if (n == name) {
                return true;
            }
        }
        return false;
    }
    void expr(const Expr* e) {
        if (!e) {
            return;
        }
        if (e->kind == Expr::Call || e->kind == Expr::MethodCall) {
            calls = true;
        }
        if ((e->kind == Expr::Borrow && e->text.starts_with("&mut")) ||
            (e->kind == Expr::RawAddress && e->text == "&raw mut") ||
            (e->kind == Expr::MethodCall && !e->args.empty())) {
            add(e->args[0].get());
        }
        for (const auto& a : e->args) {
            expr(a.get());
        }
        for (const auto& arm : e->arms) {
            expr(arm->guard.get());
            expr(arm->expr.get());
            stmt(arm->body.get());
        }
    }
    void stmt(const Stmt* st) {
        if (!st) {
            return;
        }
        if (st->kind == Stmt::Assign) {
            add(st->place.get());
        }
        expr(st->expr.get());
        expr(st->condition.get());
        expr(st->place.get());
        for (const auto& s : st->statements) {
            stmt(s.get());
        }
        stmt(st->body.get());
        stmt(st->otherwise.get());
        stmt(st->init.get());
        stmt(st->increment.get());
    }
};

std::vector<Span> merge_inactive_spans(const std::vector<Span>& spans) {
    std::vector<Span> out;
    out.reserve(spans.size());
    for (const Span s : spans) {
        if (s.start < s.end) {
            out.push_back(s);
        }
    }
    std::ranges::sort(out, [](Span a, Span b) { return a.start < b.start; });
    size_t write = 0;
    for (const Span s : out) {
        if (write == 0 || s.start > out[write - 1].end) {
            out[write++] = s;
        } else if (s.end > out[write - 1].end) {
            out[write - 1].end = s.end;
        }
    }
    out.resize(write);
    return out;
}

bool is_valid_safety_class(std::string_view tag) {
    if (tag.size() == 2 && tag[0] == 'M' && tag[1] >= '1' && tag[1] <= '7') {
        return true;
    }
    static constexpr std::string_view kClasses[] = {
        "owner", "immutable", "sync", "handle", "confined", "carried",
        "ffi",   "init",      "pun",  "raw-rw", "parts",    "alloc",
    };
    for (const auto valid : kClasses) {
        if (tag == valid) {
            return true;
        }
    }
    return false;
}

enum class SafetyParse { Missing, Valid, InvalidClass, NonDocComment };

struct SafetyVerdict {
    SafetyParse kind = SafetyParse::Missing;
    std::string bad_tag;
    Span span{};
};

void collect_preceding_comments(const Source& source, const SourceIndex& index, Span target,
                                Span trailing_window, std::vector<Span>& out) {
    const std::string_view text = source.text;
    const size_t ls = line_start_of(text, target.start);
    collect_comments_overlapping(index, {ls, target.start}, out);
    if (trailing_window.start < trailing_window.end && trailing_window.end <= text.size()) {
        collect_comments_overlapping(index, trailing_window, out);
    }
    size_t cursor = ls;
    while (cursor > 0) {
        const size_t prev_end = cursor - 1;
        const size_t prev_start = line_start_of(text, prev_end);
        const std::string_view line = text.substr(prev_start, prev_end - prev_start);
        if (line_is_blank(line)) {
            break;
        }
        size_t non_ws = 0;
        while (non_ws < line.size() && (line[non_ws] == ' ' || line[non_ws] == '\t')) {
            ++non_ws;
        }
        if (non_ws < line.size() && line[non_ws] == '@') {
            cursor = prev_start;
            continue;
        }
        std::vector<Span> on_line;
        collect_comments_overlapping(index, {prev_start, prev_end}, on_line);
        if (on_line.empty()) {
            break;
        }
        const size_t first_c = on_line.front().start;
        if (first_c > prev_start && !line_is_blank(text.substr(prev_start, first_c - prev_start))) {
            break;
        }
        out.insert(out.end(), on_line.begin(), on_line.end());
        cursor = prev_start;
    }
}

SafetyVerdict inspect_safety_comment(std::string_view text, Span cspan) {
    SafetyVerdict verdict;
    if (cspan.start >= cspan.end || cspan.end > text.size()) {
        return verdict;
    }
    const std::string_view raw = text.substr(cspan.start, cspan.end - cspan.start);
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t nl = raw.find('\n', pos);
        const size_t line_end = nl == std::string_view::npos ? raw.size() : nl;
        std::string_view line = raw.substr(pos, line_end - pos);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1);
        }
        const bool is_doc = line.starts_with("///");
        const size_t safety_pos = line.find("SAFETY");
        if (safety_pos != std::string_view::npos) {
            const bool boundary_ok = safety_pos == 0 || !word_byte(line[safety_pos - 1]);
            const size_t after_kw = safety_pos + 6;
            const bool after_ok = after_kw == line.size() || !word_byte(line[after_kw]);
            if (boundary_ok && after_ok) {
                if (!is_doc) {
                    if (verdict.kind == SafetyParse::Missing) {
                        verdict = {SafetyParse::NonDocComment, {}, cspan};
                    }
                } else {
                    std::string_view tail = line.substr(after_kw);
                    if (tail.starts_with('(')) {
                        const size_t close = tail.find(')');
                        if (close == std::string_view::npos) {
                            return {SafetyParse::InvalidClass, std::string(tail), cspan};
                        }
                        std::string_view tag = tail.substr(1, close - 1);
                        while (!tag.empty() && (tag.front() == ' ' || tag.front() == '\t')) {
                            tag.remove_prefix(1);
                        }
                        while (!tag.empty() && (tag.back() == ' ' || tag.back() == '\t')) {
                            tag.remove_suffix(1);
                        }
                        if (is_valid_safety_class(tag)) {
                            return {SafetyParse::Valid, {}, cspan};
                        }
                        return {SafetyParse::InvalidClass, std::string(tag), cspan};
                    }
                    if (verdict.kind == SafetyParse::Missing) {
                        verdict = {SafetyParse::InvalidClass, "", cspan};
                    }
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return verdict;
}

void check_safety_target(const Source& source, const SourceIndex& index, Span target,
                         Span trailing_window, Span extra_doc, std::string op,
                         std::string missing_msg, std::vector<Diagnostic>& out) {
    std::vector<Span> comments;
    if (extra_doc.start < extra_doc.end && extra_doc.end <= source.text.size()) {
        comments.push_back(extra_doc);
    }
    collect_preceding_comments(source, index, target, trailing_window, comments);

    SafetyVerdict best;
    for (const Span c : comments) {
        const SafetyVerdict v = inspect_safety_comment(source.text, c);
        if (v.kind == SafetyParse::Valid) {
            return;
        }
        if ((v.kind == SafetyParse::InvalidClass && best.kind != SafetyParse::InvalidClass) ||
            (v.kind == SafetyParse::NonDocComment && best.kind == SafetyParse::Missing)) {
            best = v;
        }
    }

    if (best.kind == SafetyParse::InvalidClass) {
        std::string msg = best.bad_tag.empty()
                              ? "invalid `/// SAFETY(...)` tag: specify a safety class in "
                                "parentheses (owner, immutable, sync, handle, confined, "
                                "carried, ffi, init, pun, raw-rw, parts, alloc)"
                              : "invalid SAFETY class '" + best.bad_tag +
                                    "' (expected owner, immutable, sync, handle, confined, "
                                    "carried, ffi, init, pun, raw-rw, parts, alloc)";
        auto d = diagnostic_rules::error(
            source, diagnostic_rules::safety_invalid_tag, best.span, std::move(msg), std::move(op),
            "Tag unsafe code with `/// SAFETY(<class>): <justification>`.");
        out.push_back(std::move(d));
        return;
    }

    std::string note = best.kind == SafetyParse::NonDocComment
                           ? "Use a `/// SAFETY(<class>): <justification>` doc comment rather "
                             "than `//`."
                           : "Document the safety invariant above the unsafe construct using "
                             "`/// SAFETY(<class>): <justification>`.";
    auto d = diagnostic_rules::error(source, diagnostic_rules::safety_missing_tag, target,
                                     std::move(missing_msg), std::move(op), std::move(note));
    out.push_back(std::move(d));
}

// Bind a directive to a source offset first, then to the declaration or immediate
// statement encountered by the checked AST walk. Never search neighboring lines when
// deciding whether a particular finding has an exception.
struct UnitRules {
    using Rule = diagnostic_rules::Rule;
    const LintPolicy& policy;
    const Source& source;
    const SourceIndex& index;
    std::vector<Diagnostic>& out;
    const LintLevel recursion = policy.level(diagnostic_rules::direct_recursion.name);
    const LintLevel unsafe = policy.level(diagnostic_rules::explicit_unsafe_block.name);
    const LintLevel imports = policy.level(diagnostic_rules::unused_import.name);
    const LintLevel discard = policy.level(diagnostic_rules::needless_discard.name);
    const LintLevel unused_private =
        policy.level(diagnostic_rules::unused_private_declaration.name);
    const LintLevel conversion = policy.level(diagnostic_rules::redundant_conversion.name);
    const LintLevel error_discard = policy.level(diagnostic_rules::unexplained_error_discard.name);
    const LintLevel move = policy.level(diagnostic_rules::redundant_return_move.name);

    std::vector<const Unit*> unused_modules = {};
    struct Exception {
        Span comment;
        std::string_view rule;
        std::string_view reason;
        bool legacy_code;
        bool used = false;
    };
    std::map<size_t, std::vector<Exception>> exceptions = {};

    void invalid(Span span, std::string message) {
        const auto& rule = diagnostic_rules::invalid_lint_directive;
        Diagnostic d;
        d.code = rule.code;
        d.message = std::move(message);
        d.span = span;
        d.location = source.locate(span);
        d.lint_level = LintLevel::Error;
        d.facts.emplace(rule.kind, rule.name, "allow");
        out.push_back(std::move(d));
    }

    void directives() {
        if (!index.structured) {
            return;
        }
        const std::string_view text = source.text;
        // Work upwards so adjacent directives for distinct rules share one target.
        size_t next = text.size(), target = text.size();
        for (auto it = index.comments.rbegin(); it != index.comments.rend(); ++it) {
            const Span span = *it;
            const auto comment = text_of(source, span);
            if (!is_lint_directive(comment)) {
                continue;
            }
            const auto body = strip_space(comment.substr(2));
            // Checked independently by the existing deprecation checker.
            if (body == "agni:allow(W0937)") {
                continue;
            }
            constexpr std::string_view prefix = "agni:allow(";
            const size_t close = body.find(')');
            const auto suffix = close == std::string_view::npos
                                    ? std::string_view{}
                                    : strip_space(body.substr(close + 1));
            const auto reason =
                suffix.starts_with('-') ? strip_space(suffix.substr(1)) : std::string_view{};
            const size_t line = line_start_of(text, span.start);
            if (!line_is_blank(text.substr(line, span.start - line)) || !body.starts_with(prefix) ||
                close == std::string_view::npos || close <= prefix.size() ||
                (!suffix.empty() && reason.empty())) {
                invalid(span, "malformed lint exception; use a separate line: "
                              "// agni:allow(rule.name) - reason");
                continue;
            }
            const auto key = body.substr(prefix.size(), close - prefix.size());
            // Only these historical codes identified one of the configurable checks.
            // W0922 also diagnoses std facades and W0928 once covered other findings.
            const bool legacy = key == "W0938" || key == "W0939";
            const auto name = legacy ? lint_rule_name(key) : key;
            if (!is_lint_rule(name)) {
                invalid(span, "unknown lint rule `" + std::string(name) + "` in agni:allow");
                continue;
            }
            const auto level = policy.level(name);
            const auto label = "exception for `" + std::string(name) + "`";
            if (level == LintLevel::Forbid) {
                invalid(span, label + " is forbidden by " + policy.origin(name));
                continue;
            }
            if (level == LintLevel::Error && reason.empty()) {
                invalid(span, label + " requires a nonempty reason after `-`");
                continue;
            }
            const size_t pos = span.end == text.size()
                                   ? std::string_view::npos
                                   : text.find_first_not_of(" \t\r", span.end + 1);
            if (level == LintLevel::Off || pos == std::string_view::npos || text[pos] == '\n') {
                invalid(span, "stale " + label +
                                  (level == LintLevel::Off
                                       ? " because the rule is off"
                                       : " without an adjacent declaration or statement"));
                continue;
            }
            if (pos != next) {
                target = pos;
            }
            next = span.start;
            auto& at = exceptions[target];
            if (std::ranges::any_of(at, [&](const Exception& ex) { return ex.rule == name; })) {
                invalid(span, "duplicate " + label);
                continue;
            }
            at.push_back({span, name, reason, legacy});
        }
    }

    static std::string preview(std::string_view name, std::string_view reason) {
        std::string text = "// agni:allow(" + std::string(name) + ")";
        if (!reason.empty()) {
            text += " - ";
            text += reason;
        }
        return text;
    }

    bool allow(std::string_view name, Span site) {
        if (exceptions.empty() || site.start >= site.end) {
            return false;
        }
        if (auto found = exceptions.find(site.start); found != exceptions.end()) {
            for (auto& ex : found->second) {
                if (ex.rule == name) {
                    // A migration preview never supplies a reason or grants an exception.
                    if (ex.legacy_code && !ex.used) {
                        invalid(ex.comment, "obsolete lint code; review this replacement: " +
                                                preview(name, ex.reason));
                    }
                    ex.used = true;
                    return !ex.legacy_code;
                }
            }
        }
        return false;
    }

    void finish() {
        for (const auto& [_, group] : exceptions) {
            for (const auto& ex : group) {
                if (!ex.used) {
                    invalid(ex.comment,
                            "unused exception for `" + std::string(ex.rule) +
                                "`; no matching finding on the next declaration or statement");
                }
            }
        }
    }

    // Bare allow(CODE) remains ordinary prose. Offer guidance on the actual error
    // only when a separate, adjacent comment has an unambiguous intent.
    void migration_note(Diagnostic& d, const Rule& rule, Span site) const {
        const std::string_view text = source.text;
        const size_t start = line_start_of(text, site.start);
        if (start == 0 || !line_is_blank(text.substr(start, site.start - start))) {
            return;
        }
        const size_t prior = line_start_of(text, start - 1);
        const auto line = strip_space(text.substr(prior, start - 1 - prior));
        if (!line.starts_with("//")) {
            return;
        }
        const auto body = strip_space(line.substr(2));
        const std::string old = "allow(" + d.code + ")";
        if (!body.starts_with(old)) {
            return;
        }
        const auto rest = strip_space(body.substr(old.size()));
        const auto reason =
            rest.starts_with('-') ? strip_space(rest.substr(1)) : std::string_view{};
        if (!rest.empty() && reason.empty()) {
            return;
        }
        if (d.lint_level == LintLevel::Forbid) {
            d.facts->notes.push_back(old + " cannot override a forbidden rule.");
        } else if (reason.empty()) {
            d.facts->notes.push_back(old + " needs the rule name `" + rule.name +
                                     "` and an explicit reason to request an exception.");
        } else {
            d.facts->notes.push_back("Review this replacement for " + old + ": " +
                                     preview(rule.name, reason));
        }
    }

    void report(Diagnostic d, const Rule& rule, LintLevel level, Span site, Span owner = {}) {
        if (level == LintLevel::Off || allow(rule.name, site) || allow(rule.name, owner)) {
            return;
        }
        d.code = rule.code;
        d.lint_level = level;
        d.location = source.locate(d.span);
        if (policy.configured) {
            d.facts.emplace(rule.kind, rule.name, "lint");
            if (level == LintLevel::Forbid) {
                d.message += " (forbidden by " + policy.origin(rule.name) + ")";
            }
            if (level >= LintLevel::Error && (d.code == "W0938" || d.code == "W0939")) {
                migration_note(d, rule, site);
            }
        }
        out.push_back(std::move(d));
    }
};

const diagnostic_rules::Rule& idiom_rule(Idiom id) {
    static constexpr diagnostic_rules::Rule entries[] = {
#define AGNI_IDIOM(name, code, severity, description) {#code, "conservative", #name},
#include "lint_idioms.def"
#include "lint_quality.def"
#undef AGNI_IDIOM
    };
    return entries[static_cast<size_t>(id) - static_cast<size_t>(Idiom::LastCoreRule) - 1];
}

// One lazy declaration index per lint request. Key calls by checker-assigned link
// identity or template address, never by a spelling in the caller.
struct LintTargets {
    struct Target {
        const Unit* owner;
        const Function* function;
    };
    std::unordered_map<std::string_view, Target> direct;
    std::unordered_map<const Function*, Target> templates;
    bool indexed = false;

    const Target* find(const Program& program, const Expr& call) {
        if (call.kind != Expr::Call || (call.link_name.empty() && !call.instance_call)) {
            return nullptr;
        }
        if (!indexed) {
            for (const auto& u : program.units) {
                for (const auto& f : u->module.functions) {
                    if (f.poisoned || f.partial_body || f.placeholder || f.instance || f.closure ||
                        f.c_abi != Function::CAbi::None) {
                        continue;
                    }
                    Target target{u.get(), &f};
                    if (!f.link_name.empty()) {
                        auto [it, fresh] = direct.emplace(f.link_name, target);
                        if (!fresh) {
                            it->second.function = nullptr;
                        }
                    }
                    if (!f.generics.empty()) {
                        templates.emplace(&f, target);
                    }
                }
            }
            indexed = true;
        }
        if (call.instance_call) {
            auto it = templates.find(call.instance_call->generic);
            return it == templates.end() ? nullptr : &it->second;
        }
        auto it = direct.find(call.link_name.str());
        return it == direct.end() || !it->second.function ? nullptr : &it->second;
    }
};

struct Linter {
    LintTargets& targets;
    UnitRules& rules;
    const Unit& unit;
    const Program& program;
    const Source& source;
    const SourceIndex& index;
    const std::unordered_set<const Function*>& conformance_fns;
    std::vector<Span> merged_inactive;
    std::vector<Diagnostic>& out;
    LocalUses used_symbols;
    Span current_fn_span = {};
    bool check_safety = false;
    const Function* enclosing = nullptr;
    Function* generic_function = nullptr;
    std::optional<borrow_results::Storage> result_storage = {};
    std::optional<const Function*> slice_empty = {}, option_ok_or = {};
    size_t loop_depth = 0;
    IntegerGuards integer_guards = {};
    const bool quality_enabled = std::any_of(
        rules.policy.settings.begin() + static_cast<size_t>(Idiom::unnecessary_mutability),
        rules.policy.settings.end(),
        [](const auto& setting) { return setting.level != LintLevel::Off; });

    bool is_inactive(Span s) const {
        if (s.start >= s.end || merged_inactive.empty()) {
            return false;
        }
        const auto it = std::upper_bound(merged_inactive.begin(), merged_inactive.end(), s.start,
                                         [](size_t pos, Span span) { return pos < span.start; });
        if (it == merged_inactive.begin()) {
            return false;
        }
        const Span prev = *(it - 1);
        return prev.start <= s.start && s.end <= prev.end;
    }

    bool used_in_inactive_block(std::string_view name) const {
        const auto it = index.code_words.find(name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& s : it->second) {
            if (s.start >= current_fn_span.start && s.end <= current_fn_span.end &&
                is_inactive(s)) {
                return true;
            }
        }
        return false;
    }

    void emit(std::string code, std::string message, Span span,
              std::optional<std::string> fix = std::nullopt) {
        Diagnostic d;
        d.code = std::move(code);
        d.message = std::move(message);
        d.span = span;
        d.location = source.locate(d.span);
        d.fix = std::move(fix);
        out.push_back(std::move(d));
    }

    void counting_for(const Stmt& st) {
        const auto* init = st.init.get();
        const auto* cond = st.condition.get();
        const auto* step = st.increment.get();
        if (!init || !cond || !step || !st.body || init->kind != Stmt::Binding ||
            !init->mutable_binding || !init->expr || cond->kind != Expr::Binary ||
            (cond->text != "<" && cond->text != "<=") || cond->args.size() != 2 ||
            step->kind != Stmt::Assign || !step->place || !step->expr) {
            return;
        }
        const auto& name = init->name;
        const auto one = [](const Expr& e) {
            return e.kind == Expr::Integer && e.literal == Expr::Literal::Number && e.text == "1";
        };
        const auto named = [&](const Expr& e) { return e.kind == Expr::Name && e.text == name; };
        // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
        const auto& value = *step->expr;
        const bool plus_one = value.kind == Expr::Binary && value.text == "+" &&
                              value.args.size() == 2 && one(*value.args[1]);
        const bool steps_one = step->op == "+="  ? one(value) || plus_one
                               : step->op == "=" ? plus_one && named(*value.args[0])
                                                 : false;
        if (name.starts_with('$') || !named(*cond->args[0]) || !named(*step->place) || !steps_one) {
            return;
        }
        const auto& start = *init->expr;
        const auto& stop = *cond->args[1];
        const auto start_root = simple_bound(start);
        const auto stop_root = simple_bound(stop);
        if (!start_root || !stop_root) {
            return;
        }
        // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
        // the rewrite keeps `i`'s type only when every non-literal bound already has it.
        const auto& type = init->type;
        if (!type.integer()) {
            return;
        }
        const bool start_literal = start_root->empty(), stop_literal = stop_root->empty();
        if (start_literal && stop_literal ? !(type == Type{"i32"})
                                          : (!start_literal && !(start.type == type)) ||
                                                (!stop_literal && !(stop.type == type))) {
            return;
        }
        Touched touched;
        touched.stmt(st.body.get());
        if (touched.has(name) || (!stop_literal && touched.has(*stop_root))) {
            return;
        }
        // A bound read through a mutable reference / pointer can change inside any call that
        // is handed the same reference (`bump(p)` with `p.n`), which the names above miss.
        if (!stop_literal) {
            const auto* root = bound_root(stop);
            if (!root) {
                return;
            }
            const auto& root_type = root->type;
            if (root_type.pointer() || (touched.calls && (root_type.contains_mutable_borrow() ||
                                                          root_type.contains_ref_struct()))) {
                return;
            }
        }
        // The head's parentheses: `(` after `for` (a label comes before it), `)` before the body.
        const auto open = source.text.find('(', st.span.start);
        const auto body = st.body->span.start;
        if (open == std::string::npos || body > source.text.size() || open >= body) {
            return;
        }
        auto close = source.text.rfind(')', body);
        if (close == std::string::npos || close <= open) {
            return;
        }
        const auto first = text_of(source, start.span), last = text_of(source, stop.span);
        if (first.empty() || last.empty()) {
            return;
        }
        std::string fix = "(";
        fix.append(name).append(" in ").append(first);
        fix.append(cond->text == "<=" ? "..=" : "..").append(last).append(")");
        emit("W0920", "counting `for` loop: write `for " + fix + "`", {open, close + 1}, fix);
    }

    void check_unused_binding(std::string_view name, int symbol, Span stmt_span, Span id_span) {
        if (name.empty() || name[0] == '_' || name[0] == '$' || symbol < 0 ||
            used_symbols.contains(symbol) || used_in_inactive_block(name)) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kUnusedVarWords = {
            "unused", "keep",  "kept",        "guard", "raii",  "drop",
            "hold",   "alive", "placeholder", "todo",  "fixme", "debug",
        };
        if (has_intentional_comment(source, index, stmt_span, "W0923", "unused_variable",
                                    kUnusedVarWords)) {
            return;
        }
        std::optional<std::string> fix;
        if (text_of(source, id_span) == name) {
            fix = "_" + std::string(name);
        }
        emit("W0923", "unused variable `" + std::string(name) + "`", id_span, std::move(fix));
    }

    // Only a resolved literal variant has a known raw value. An open C enum
    // variable can contain a value outside the set of declared discriminants.
    bool literal_repr_fits(const Expr& e, const Type& dst) const {
        if (e.kind != Expr::PointerMethod || e.text != "distinct_repr" || e.args.size() != 1) {
            return false;
        }
        const auto& v = *e.args.front();
        // Open C enumerators lower to a resolved representation round trip.
        if (v.kind == Expr::PointerMethod && v.text == "distinct_repr" && v.args.size() == 1 &&
            v.args.front()->constant && v.args.front()->type == e.type) {
            return integer_fits(*v.args.front()->constant, dst.bits(), dst.signed_int());
        }
        if (v.kind != Expr::Variant || v.symbol < 0 || v.type.form != Type::Named ||
            !program.enumerations) {
            return false;
        }
        const auto it = program.enumerations->find(v.type.name);
        const auto ordinal = static_cast<size_t>(v.symbol);
        if (it == program.enumerations->end() || !it->second->repr_type ||
            ordinal >= it->second->variants.size()) {
            return false;
        }
        const auto& choice = it->second->variants[ordinal];
        return integer_fits(choice.has_discriminant ? choice.discriminant_value : Wide{ordinal},
                            dst.bits(), dst.signed_int());
    }

    void check_lossy_cast(const Expr& e) {
        if (e.redundant_cast || e.dyn_interface != nullptr || e.args.size() != 1) {
            return;
        }
        const auto whole = text_of(source, e.span);
        if (whole.empty() || !contains_as_keyword(whole)) {
            return;
        }
        const Type& src = e.args[0]->type;
        const Type& dst = e.type;
        if (src.form == Type::Parameter || dst.form == Type::Parameter) {
            return;
        }
        if ((src.bits() == 0 && !src.pointer()) || (dst.bits() == 0 && !dst.pointer())) {
            return;
        }
        if (dst.integer() &&
            (expr_fits_integer(*e.args[0], dst.bits(), dst.signed_int()) ||
             integer_guards.fits(*e.args[0], dst) || literal_repr_fits(*e.args[0], dst))) {
            return;
        }
        std::string reason;
        if (src.integer() && dst.integer()) {
            const bool lossless =
                (src.signed_int() == dst.signed_int() && dst.bits() >= src.bits()) ||
                (!src.signed_int() && dst.signed_int() && dst.bits() > src.bits());
            if (lossless) {
                return;
            }
            if (dst.bits() < src.bits() && src.signed_int() != dst.signed_int()) {
                reason = "narrowing and sign-changing";
            } else if (dst.bits() < src.bits()) {
                reason = "narrowing";
            } else {
                reason = "sign-changing";
            }
        } else if (src.floating() && dst.integer()) {
            reason = "truncating float-to-integer";
        } else if (src.floating() && dst.floating() && dst.bits() < src.bits()) {
            reason = "narrowing float";
        } else if ((src.pointer() && dst.integer()) || (src.integer() && dst.pointer())) {
            reason = "pointer/integer";
        } else {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kCastWords = {
            "truncat",    "wrap",  "lossy", "narrow",  "sign",   "clamped", "clamp", "bounded",
            "bounds",     "range", "fits",  "checked", "safe",   "safety",  "bit",   "reinterp",
            "provenance", "ffi",   "abi",   "c_int",   "c_size", "syscall", "win32", "posix",
        };
        if (has_intentional_comment(source, index, e.span, "W0925", "lossy_cast", kCastWords)) {
            return;
        }
        emit("W0925",
             reason + " cast `" + display_diagnostic_type(program, src) + " as " +
                 display_diagnostic_type(program, dst) + "`",
             e.span);
    }

    static bool builtin_failure(const Expr* expr) {
        // The checker rewrites only the built-in assert. A user function called
        // assert, a debug-only check or an arbitrary predicate may return normally.
        return expr && expr->kind == Expr::PointerMethod && expr->text == "assert" &&
               !expr->args.empty() && expr->args[0]->kind == Expr::Boolean &&
               expr->args[0]->text == "false";
    }

    // A straight-line reporting helper may print diagnostics before failing.
    // Do not infer termination by name, through indirect calls, or past any
    // expression that could return from the enclosing function.
    static bool reporting_expression(const Expr& e) {
        if (!e.arms.empty() || e.kind == Expr::Try || e.count) {
            return false;
        }
        return std::all_of(e.args.begin(), e.args.end(),
                           [](const auto& arg) { return arg && reporting_expression(*arg); });
    }

    bool assertion_failure(const Expr* expr) const {
        if (!expr || builtin_failure(expr)) {
            return expr != nullptr;
        }
        const auto* target = targets.find(program, *expr);
        if (!target || target->owner != &unit || target->function->async_function) {
            return false;
        }
        const auto* body = target->function->body.get();
        if (!body || body->kind != Stmt::Block || body->statements.empty()) {
            return false;
        }
        const auto& last = body->statements.back();
        if (last->kind != Stmt::Expression || !builtin_failure(last->expr.get()) ||
            is_inactive(last->span)) {
            return false;
        }
        return std::all_of(
            body->statements.begin(), body->statements.end() - 1, [](const auto& stmt) {
                return (stmt->kind == Stmt::Discard || stmt->kind == Stmt::Expression) &&
                       stmt->expr && reporting_expression(*stmt->expr);
            });
    }

    static bool projects_result(const Expr& e) {
        // An explicit two-arm success test or conversion to an optional uses the
        // discriminant. A default scalar or identical arms can still hide failure.
        if (e.arms.size() != 2 || !e.arms[0] || !e.arms[1] || !plain_arm(*e.arms[0]) ||
            !plain_arm(*e.arms[1])) {
            return false;
        }
        const MatchArm* success = e.arms[0].get();
        const MatchArm* failure = e.arms[1].get();
        if (success->variant == ".err" || success->variant == "err") {
            std::swap(success, failure);
        }
        if ((success->variant != ".ok" && success->variant != "ok") ||
            (failure->variant != ".err" && failure->variant != "err") || !success->expr ||
            !failure->expr) {
            return false;
        }
        const auto& yes = *success->expr;
        const auto& no = *failure->expr;
        if (yes.kind == Expr::Boolean && no.kind == Expr::Boolean) {
            return yes.text != no.text;
        }
        return e.type.form == Type::Optional && no.kind == Expr::Null &&
               (yes.kind == Expr::Present ||
                (success->symbols.size() == 1 && bound_value(&yes, success->symbols.front()) &&
                 yes.type.form != Type::Optional));
    }

    bool has_arm_rationale(Span span) const {
        // Accept prose attached directly to the error arm, regardless of which
        // verbs the author uses. Ignore headings, work markers and directives.
        const std::string_view text = source.text;
        if (span.start >= text.size()) {
            return false;
        }
        size_t pos = line_start_of(text, span.start);
        if (!line_is_blank(text.substr(pos, span.start - pos))) {
            return false;
        }
        size_t words = 0;
        bool sentence = false;
        while (pos > 0) {
            const size_t start = line_start_of(text, pos - 1);
            auto line = strip_space(text.substr(start, pos - 1 - start));
            if (!line.starts_with("//") || line.starts_with("///") || is_lint_directive(line)) {
                break;
            }
            line = strip_space(line.substr(2));
            const auto lower = to_lower_ascii(line);
            if (line.empty() || lower.find("todo") != std::string::npos ||
                lower.find("fixme") != std::string::npos ||
                lower.find("xxx") != std::string::npos) {
                return false;
            }
            sentence =
                sentence || line.ends_with('.') || line.ends_with('!') || line.ends_with(')');
            bool in_word = false;
            for (const char c : line) {
                const bool word = word_byte(c);
                words += word && !in_word;
                in_word = word;
            }
            pos = start;
        }
        return sentence && words >= 4;
    }

    void check_discarded_error(const Expr& e, Span statement) {
        if (e.args.empty()) {
            return;
        }
        Type scrut = e.args[0]->type;
        if (scrut.reference() && scrut.element) {
            scrut = *scrut.element;
        }
        if (scrut.form != Type::Result || !scrut.error || scrut.error->name == "void" ||
            projects_result(e)) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kDiscardErrWords = {
            "ignore",    "ignored",  "discard",  "best-effort", "best effort", "ok to fail",
            "non-fatal", "nonfatal", "fallback", "harmless",    "benign",      "suppress",
            "swallow",   "silent",   "shutdown", "cleanup",     "teardown",
        };
        const auto stmt_diverges = [&](auto& self, const Stmt* st) -> bool {
            if (!st) {
                return false;
            }
            switch (st->kind) {
            case Stmt::Return:
            case Stmt::Break:
            case Stmt::Continue:
                return true;
            case Stmt::Expression:
            case Stmt::Match:
                return st->expr && (st->expr->terminates || assertion_failure(st->expr.get()));
            case Stmt::Block:
                for (const auto& sub : st->statements) {
                    if (self(self, sub.get())) {
                        return true;
                    }
                }
                return false;
            case Stmt::If:
            case Stmt::IfLet:
                return self(self, st->body.get()) && self(self, st->otherwise.get());
            default:
                return false;
            }
        };
        const auto arm_diverges_or_returns_err = [&](const MatchArm& arm) -> bool {
            if (arm.terminates) {
                return true;
            }
            if (arm.expr) {
                if (arm.expr->terminates || assertion_failure(arm.expr.get())) {
                    return true;
                }
                if (arm.expr->kind == Expr::Variant && arm.expr->result_constructor &&
                    (arm.expr->text == ".err" || arm.expr->text == "err")) {
                    return true;
                }
            }
            return stmt_diverges(stmt_diverges, arm.body.get());
        };
        for (const auto& arm : e.arms) {
            if (!arm || !arm->positional || (arm->variant != ".err" && arm->variant != "err")) {
                continue;
            }
            bool discarded = false;
            if (!arm->payload_patterns.empty() && arm->payload_patterns[0] &&
                arm->payload_patterns[0]->kind == MatchPattern::Kind::Wildcard) {
                discarded = true;
            } else if (arm->payload_patterns.empty() && arm->bindings.size() == 1) {
                const auto& b = arm->bindings[0];
                if (b == "_" || (b.size() > 1 && b[0] == '_' && arm->symbols.size() == 1 &&
                                 arm->symbols[0] >= 0 && !used_symbols.contains(arm->symbols[0]))) {
                    discarded = true;
                }
            }
            if (!discarded || arm_diverges_or_returns_err(*arm)) {
                continue;
            }
            if (has_arm_rationale(arm->span) ||
                has_intentional_comment(source, index, arm->span, "W0928", "discarded_error",
                                        kDiscardErrWords, {}, CommentScope::Arm) ||
                has_intentional_comment(source, index, e.span, "W0928", "discarded_error",
                                        kDiscardErrWords, {}, CommentScope::Outer)) {
                continue;
            }
            Diagnostic d;
            d.span = arm->span;
            d.message = "discarded error payload of type `" +
                        display_diagnostic_type(program, *scrut.error) +
                        "` without comment explaining why failure is safe to ignore";
            rules.report(std::move(d), diagnostic_rules::unexplained_error_discard,
                         rules.error_discard, arm->span, statement);
        }
    }

    static bool permits_prose(LintLevel level) {
        return level == LintLevel::Warn || level == LintLevel::Info;
    }

    void check_needless_discard(const Stmt& st) {
        if (st.destructure_end || !st.expr || is_inactive(st.span)) {
            return;
        }
        const auto whole = text_of(source, st.span);
        if (!whole.starts_with("discard") || (whole.size() > 7 && word_byte(whole[7]))) {
            return;
        }
        const Type& type = st.expr->type;
        if (type.name.empty() || type.contains_linear()) {
            return;
        }
        // Deleting discard can impose a result-free requirement on callers.
        // Query the same storage as borrowing, including associated types, without
        // publishing any obligations. Phantom arguments carry no such duty.
        if (generic_function && !result_storage) {
            result_storage.emplace(program, *generic_function, true, [](uint64_t) {});
        }
        if (result_storage ? result_storage->may_store_result(type) : type.contains_result()) {
            return;
        }
        // Explicit early destruction (`discard move x`) and borrow/view termination
        // (`discard r`) are intentional lifetime boundaries rather than ignored results.
        if (st.expr->kind == Expr::Move && (!type.copyable() || type.needs_cleanup())) {
            return;
        }
        if (st.expr->kind == Expr::Name && (type.reference() || type.contains_borrow())) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kNeedlessDiscardWords = {
            "ignore", "ignored", "silent", "suppress", "keep", "placeholder", "todo", "fixme",
        };
        if (permits_prose(rules.discard) &&
            (has_intentional_comment(source, index, st.span, "W0938", "needless_discard",
                                     kNeedlessDiscardWords) ||
             has_intentional_comment(source, index, st.span, "W0928", "needless_discard",
                                     kNeedlessDiscardWords))) {
            return;
        }
        const std::string_view text = source.text;
        size_t remove_end = st.span.start + 7;
        while (remove_end < st.expr->span.start && remove_end < text.size() &&
               (text[remove_end] == ' ' || text[remove_end] == '\t' || text[remove_end] == '\r' ||
                text[remove_end] == '\n')) {
            ++remove_end;
        }
        const auto starts_with_kw = [&](std::string_view kw) {
            if (remove_end + kw.size() > text.size()) {
                return false;
            }
            const auto tail = text.substr(remove_end);
            return tail.starts_with(kw) &&
                   (tail.size() == kw.size() || !word_byte(tail[kw.size()]));
        };
        // `discard if (...) { v } else { w };` places `if` in expression position, where
        // dropping `discard` changes grammar to statement-form `if` and breaks tail values.
        if (starts_with_kw("if") || starts_with_kw("match")) {
            return;
        }
        std::optional<std::string> fix;
        Span span = {st.span.start, st.span.start + 7};
        if (remove_end == st.expr->span.start) {
            span = {st.span.start, remove_end};
            fix = std::string{};
        }
        std::string msg = type.name == "void"
                              ? "needless `discard` on `void` expression; drop `discard`"
                              : "needless `discard` on non-result value of type `" +
                                    display_diagnostic_type(program, type) + "`; drop `discard`";
        Diagnostic d;
        d.message = std::move(msg);
        d.span = span;
        d.fix = std::move(fix);
        rules.report(std::move(d), diagnostic_rules::needless_discard, rules.discard, st.span,
                     current_fn_span);
    }

    void check_redundant_return_move(const E& root_expr, Span statement) {
        visit_return_move_targets(root_expr, [&](const E& e) {
            if (!e || is_inactive(e->span)) {
                return;
            }
            if (e->kind != Expr::Move || e->args.size() != 1 || !e->args[0]) {
                return;
            }
            const Expr& inner = *e->args[0];
            if (e->span.start >= inner.span.start || e->span.end > source.text.size()) {
                return;
            }
            const auto whole = text_of(source, e->span);
            if (!whole.starts_with("move") || (whole.size() > 4 && word_byte(whole[4]))) {
                return;
            }
            if (!inner.is_place || inner.type.copyable() || !return_move_place(inner)) {
                return;
            }
            const Expr* root = &inner;
            while (root->kind == Expr::Member && !root->args.empty() && root->args[0]) {
                root = root->args[0].get();
            }
            if (root->text.empty() || root->text[0] == '$') {
                return;
            }
            static constexpr std::initializer_list<std::string_view> kRedundantMoveWords = {
                "explicit",
                "keep",
            };
            if (permits_prose(rules.move) &&
                has_intentional_comment(source, index, e->span, "W0939", "redundant_return_move",
                                        kRedundantMoveWords)) {
                return;
            }
            const std::string_view text = source.text;
            size_t remove_end = e->span.start + 4;
            while (remove_end < inner.span.start && remove_end < text.size() &&
                   (text[remove_end] == ' ' || text[remove_end] == '\t' ||
                    text[remove_end] == '\r' || text[remove_end] == '\n')) {
                ++remove_end;
            }
            std::optional<std::string> fix;
            Span span = {e->span.start, e->span.start + 4};
            if (remove_end == inner.span.start) {
                span = {e->span.start, remove_end};
                fix = std::string{};
            }
            Diagnostic d;
            d.message =
                "redundant `move` in return position; the compiler moves this returned value "
                "automatically";
            d.span = span;
            d.fix = std::move(fix);
            rules.report(std::move(d), diagnostic_rules::redundant_return_move, rules.move,
                         statement, current_fn_span);
        });
    }

#include "lint_idioms.inc"
#include "lint_quality.inc"
    // A continuing arm cannot export its own bounds. The negated predicate of
    // an unconditional early exit dominates the rest of this block.
    void visit_guard(const Stmt& st) {
        const auto before = integer_guards;
        lambda(st.condition.get(), st.span);
        integer_guards.add(*st.condition, true);
        stmt(st.body.get());
        integer_guards = before;
        integer_guards.add(*st.condition, false);
        stmt(st.otherwise.get());
        integer_guards = before;
        if (!st.otherwise && st.body && stmt_terminates(source, *st.body)) {
            integer_guards.add(*st.condition, false);
        } else {
            integer_guards.invalidate_writable();
        }
    }

    void stmt(const Stmt* st, bool restrictions_only = false) {
        if (!st) {
            return;
        }
        if (!restrictions_only && st->kind == Stmt::If && plain_guard(st->condition.get())) {
            visit_guard(*st);
            return;
        }
        if (integer_guards.size == 0 && !st->range_for) {
            visit_statement(st, restrictions_only);
            integer_guards.size = 0;
            remember_assertion(*st, restrictions_only);
            return;
        }
        const bool simple =
            st->kind == Stmt::Return || st->kind == Stmt::Binding || st->kind == Stmt::Expression ||
            (st->kind == Stmt::Assign && st->place && st->place->kind == Expr::Name);
        if (simple) {
            Touched effects;
            effects.expr(st->expr.get());
            if (effects.calls || !effects.names.empty() ||
                (st->expr && st->expr->kind == Expr::Match)) {
                integer_guards.invalidate_writable();
            }
        } else if (st->kind != Stmt::Block || st->unsafe_block || st->range_for || st->for_in) {
            integer_guards.invalidate_writable();
        }
        const auto before = integer_guards;
        RangeBounds range;
        if (!restrictions_only && st->range_for && range.read(*st)) {
            range.outer = integer_guards.ranges;
            integer_guards.ranges = &range;
        }
        visit_statement(st, restrictions_only);
        integer_guards = before;
        if (!simple || st->kind == Stmt::Assign) {
            integer_guards.invalidate_writable();
        }
        remember_assertion(*st, restrictions_only);
    }

    void remember_assertion(const Stmt& st, bool restrictions_only) {
        if (restrictions_only || st.kind != Stmt::Expression || !st.expr ||
            st.expr->kind != Expr::PointerMethod || st.expr->text != "assert" ||
            st.expr->args.empty() || !plain_guard(st.expr->args.front().get())) {
            return;
        }
        integer_guards.add(*st.expr->args.front(), true);
    }

    void visit_statement(const Stmt* st, bool restrictions_only) {
        if (!st) {
            return;
        }
        if (rules.unsafe != LintLevel::Off && st->unsafe_block && !is_inactive(st->span) &&
            text_of(source, st->span).starts_with("unsafe")) {
            Diagnostic d;
            d.span = {st->span.start, st->span.start + 6};
            d.message = "explicit `unsafe` block in checked source";
            rules.report(std::move(d), diagnostic_rules::explicit_unsafe_block, rules.unsafe,
                         st->span, current_fn_span);
        }
        if (!restrictions_only && st->kind == Stmt::For) {
            if (rules.policy.generated || !manual_index(*st)) {
                counting_for(*st);
            }
        } else if (st->kind == Stmt::Discard && rules.discard != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.discard))) {
            check_needless_discard(*st);
        } else if (rules.move != LintLevel::Off &&
                   (!restrictions_only || !permits_prose(rules.move)) &&
                   (st->kind == Stmt::Return ||
                    (st->kind == Stmt::Expression && st->expr && st->expr->kind == Expr::Try &&
                     st->expr->text == "$return"))) {
            check_redundant_return_move(st->expr, st->span);
        } else if (!restrictions_only && st->kind == Stmt::Binding && !st->destructure_end) {
            Span search = st->span;
            if (st->expr && st->expr->span.start > search.start &&
                st->expr->span.start < search.end) {
                search.end = st->expr->span.start;
            }
            if (!st->destructure_part) {
                const Span let_kw =
                    find_ident_span(source, search, st->mutable_binding ? "var" : "let");
                if (let_kw.end < search.end &&
                    text_of(source, let_kw) == (st->mutable_binding ? "var" : "let")) {
                    search.start = let_kw.end;
                }
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (!restrictions_only && st->kind == Stmt::IfLet) {
            Span search = st->span;
            if (st->condition && st->condition->span.start > search.start &&
                st->condition->span.start < search.end) {
                search.end = st->condition->span.start;
            }
            const Span let_kw = find_ident_span(source, search, "let");
            if (let_kw.end < search.end && text_of(source, let_kw) == "let") {
                search.start = let_kw.end;
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (!restrictions_only && st->kind == Stmt::Block && !st->range_for && !st->for_in) {
            if (check_safety && st->unsafe_block && !is_inactive(st->span)) {
                check_unsafe_block_safety(*st);
            }
            static constexpr std::initializer_list<std::string_view> kUnreachWords = {
                "unreachable", "dead",  "stub",     "placeholder", "todo",
                "fixme",       "debug", "fallback", "defensive",   "exhaustive",
            };
            bool ended = false;
            bool warned = false;
            for (size_t i = 0; i < st->statements.size(); ++i) {
                const auto& s = st->statements[i];
                if (!s || is_inactive(s->span)) {
                    continue;
                }
                if (ended) {
                    if (!warned && s->span.start < s->span.end && !s->destructure_end &&
                        !s->destructure_part &&
                        !has_intentional_comment(source, index, s->span, "W0926",
                                                 "unreachable_code", kUnreachWords)) {
                        emit("W0926", "unreachable code after diverging statement", s->span);
                    }
                    // W0926 only concerns the first unreachable statement. A restriction
                    // still applies to the remaining explicitly written source.
                    if (rules.recursion == LintLevel::Off && rules.unsafe == LintLevel::Off &&
                        rules.discard < LintLevel::Error && rules.move < LintLevel::Error) {
                        return;
                    }
                    warned = true;
                    stmt(s.get(), true);
                    continue;
                }
                if (enclosing && !rules.policy.generated && !st->unsafe_block &&
                    !condition_gated_block(source, *st)) {
                    const auto* next =
                        i + 1 < st->statements.size() ? st->statements[i + 1].get() : nullptr;
                    if (next && is_inactive(next->span)) {
                        next = nullptr;
                    }
                    idiom_statement(*s, next);
                    if (quality_enabled) {
                        quality_statement(*s, next);
                    }
                }
                stmt(s.get());
                if (stmt_terminates(source, *s)) {
                    ended = true;
                }
            }
            return;
        }
        for (const auto& s : st->statements) {
            stmt(s.get(), restrictions_only);
        }
        const bool loop = quality_enabled && (st->kind == Stmt::While || st->kind == Stmt::For);
        loop_depth += loop;
        stmt(st->body.get(), restrictions_only);
        loop_depth -= loop;
        stmt(st->otherwise.get(), restrictions_only);
        stmt(st->init.get(), restrictions_only);
        stmt(st->increment.get(), restrictions_only);
        lambda(st->expr.get(), st->span, restrictions_only);
        lambda(st->condition.get(), st->span, restrictions_only);
        lambda(st->place.get(), st->span, restrictions_only);
    }
    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void redundant_cast(const Expr& e, Span statement) {
        const auto operand = text_of(source, e.args[0]->span);
        const auto whole = text_of(source, e.span);
        if (operand.empty() || whole.empty()) {
            return;
        }
        Diagnostic d;
        d.span = e.span;
        d.fix = std::string(operand);
        d.message = "redundant `as " + display_diagnostic_type(program, e.type) +
                    "`: the value already converts here";
        rules.report(std::move(d), diagnostic_rules::redundant_conversion, rules.conversion,
                     statement, current_fn_span);
    }
    // Match arms hold statement bodies and pattern bindings.
    void lambda(const Expr* e, Span statement, bool restrictions_only = false) {
        if (!e) {
            return;
        }
        if (!restrictions_only && !rules.policy.generated && !is_inactive(e->span)) {
            length_test(*e, statement);
            if (quality_enabled) {
                quality_expression(*e, statement);
            }
            if (e->kind == Expr::Call) {
                boolean_runs(*e, statement);
            }
            if (e->kind == Expr::Match) {
                if (enabled(Idiom::manual_try) || enabled(Idiom::nested_success_path)) {
                    result_match(*e, statement);
                }
                nested_pattern(*e, statement);
            }
        }
        if (rules.recursion != LintLevel::Off && enclosing &&
            (e->kind == Expr::Call || e->kind == Expr::MethodCall) && !is_inactive(e->span)) {
            // Generic calls point at the template even before concrete specialization.
            // Indirect calls have no direct link identity. Never infer a target from text.
            const bool self = e->instance_call ? e->instance_call->generic == enclosing
                                               : !enclosing->link_name.empty() &&
                                                     e->link_name.str() == enclosing->link_name;
            if (self) {
                Diagnostic d;
                d.span = e->span;
                d.message = "direct recursive call to `" + enclosing->name +
                            "`; this restriction also covers calls with a base case";
                rules.report(std::move(d), diagnostic_rules::direct_recursion, rules.recursion,
                             statement, current_fn_span);
            }
        }
        if (!restrictions_only && e->redundant_cast) {
            if (rules.conversion != LintLevel::Off) {
                redundant_cast(*e, statement);
            }
        } else if (!restrictions_only && e->kind == Expr::Cast) {
            check_lossy_cast(*e);
        } else if (!restrictions_only && e->kind == Expr::Match) {
            if (rules.error_discard != LintLevel::Off) {
                check_discarded_error(*e, statement);
            }
        }
        if (e->count) {
            lambda(e->count.get(), statement, restrictions_only);
        }
        for (const auto& arm : e->arms) {
            if (!arm) {
                continue;
            }
            for (size_t i = 0;
                 !restrictions_only && i < arm->bindings.size() && i < arm->symbols.size(); ++i) {
                Span id_span = arm->span;
                add_pattern_binding_spans(source, *arm, arm->bindings[i], id_span);
                check_unused_binding(arm->bindings[i], arm->symbols[i], arm->span, id_span);
            }
            lambda(arm->guard.get(), statement, restrictions_only);
            lambda(arm->expr.get(), statement, restrictions_only);
            stmt(arm->body.get(), restrictions_only);
        }
        // Only the right operand can rely on the short-circuit predicate.
        // A call or a write there may invalidate evidence about a mutable value.
        if (!restrictions_only && e->kind == Expr::Binary && e->link_name.empty() &&
            (e->text == "&&" || e->text == "||") && e->args.size() == 2 &&
            plain_guard(e->args.front().get())) {
            const auto& left = *e->args.front();
            const auto* right = e->args.back().get();
            lambda(&left, statement);
            const auto before = integer_guards;
            if (immutable_guard(left) || plain_guard(right)) {
                integer_guards.add(left, e->text == "&&");
            }
            lambda(right, statement);
            integer_guards = before;
            return;
        }
        for (const auto& a : e->args) {
            lambda(a.get(), statement, restrictions_only);
        }
    }

    static bool rv_entry_covered_by(const ReceiverView& view, const ReceiverViewEntry& entry) {
        for (const auto& allow : view.entries) {
            if (allow.field_indices.size() <= entry.field_indices.size() &&
                std::equal(allow.field_indices.begin(), allow.field_indices.end(),
                           entry.field_indices.begin()) &&
                (allow.exclusive || !entry.exclusive)) {
                return true;
            }
        }
        return false;
    }

    void check_unsafe_block_safety(const Stmt& st) {
        if (st.span.start >= st.span.end || st.span.end > source.text.size()) {
            return;
        }
        Span header_end = st.span;
        const size_t le = line_end_of(source.text, st.span.start);
        header_end.end = std::min(st.span.end, le);
        check_safety_target(source, index, st.span, header_end, {}, "unsafe-block",
                            "untagged `unsafe` block; add a `/// SAFETY(<class>): ...` comment",
                            out);
    }

    void check_receiver_view(const Function& f) {
        if (!f.public_symbol || !f.receiver_view_written || !f.exported_receiver_view.active ||
            !f.inferred_receiver_view.active ||
            f.receiver_view_span.end <= f.receiver_view_span.start) {
            return;
        }
        // Only suggest narrowing when the body itself respects the written view.
        for (const auto& used : f.inferred_receiver_view.entries) {
            if (!rv_entry_covered_by(f.exported_receiver_view, used)) {
                return;
            }
        }
        bool strictly_wider = false;
        for (const auto& allow : f.exported_receiver_view.entries) {
            if (!rv_entry_covered_by(f.inferred_receiver_view, allow)) {
                strictly_wider = true;
                break;
            }
        }
        if (!strictly_wider) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kReceiverViewWords = {
            "future", "compat", "reserved", "api", "contract", "interface", "stable", "keep",
        };
        if (has_intentional_comment(source, index, f.receiver_view_span, "W0929", "receiver_view",
                                    kReceiverViewWords, f.doc) ||
            has_intentional_comment(source, index, f.span, "W0929", "receiver_view",
                                    kReceiverViewWords, f.doc)) {
            return;
        }
        const std::string narrowed = format_receiver_view(program, f, f.inferred_receiver_view);
        if (narrowed.empty()) {
            return;
        }
        emit("W0929",
             "receiver view is wider than needed by method body; narrow to `" + narrowed + "`",
             f.receiver_view_span, narrowed);
    }

    void check_function(Function& f) {
        if (f.instance || f.poisoned || f.partial_body) {
            return;
        }
        current_fn_span = f.span;
        check_receiver_view(f);
        if (!rules.policy.generated && enabled(Idiom::ambiguous_boolean_parameters)) {
            boolean_parameters(f);
        }
        used_symbols.symbols.clear();
        used_symbols.track_mutations =
            !rules.policy.generated && enabled(Idiom::unnecessary_mutability);
        collect_used_symbols_stmt(f.body.get(), used_symbols);

        const bool skip_params =
            f.builtin || f.default_body_template || f.c_abi != Function::CAbi::None ||
            !f.destructor_target.empty() || f.conformance_statement.has_value() ||
            !f.also_implements.empty() || f.conformance_qualifier.has_value() ||
            f.has_default_body || f.bound_interface != nullptr || f.dyn_interface != nullptr ||
            f.async_body != nullptr || conformance_fns.contains(&f);
        if (!skip_params && f.body) {
            static constexpr std::initializer_list<std::string_view> kUnusedParamWords = {
                "unused", "ignored", "ignore",      "callback", "abi",  "signature", "interface",
                "trait",  "stub",    "placeholder", "reserved", "todo", "fixme",     "future",
            };
            for (const auto& p : f.parameters) {
                if (p.name.empty() || p.name == "self" || p.name[0] == '_' || p.name[0] == '$' ||
                    p.symbol < 0 || used_symbols.contains(p.symbol) ||
                    used_in_inactive_block(p.name)) {
                    continue;
                }
                if (has_intentional_comment(source, index, p.span, "W0924", "unused_parameter",
                                            kUnusedParamWords, f.doc)) {
                    continue;
                }
                const Span id_span = find_ident_span(source, p.span, p.name);
                std::optional<std::string> fix;
                if (text_of(source, id_span) == p.name) {
                    fix = "_" + p.name;
                }
                emit("W0924", "unused parameter `" + p.name + "`", id_span, std::move(fix));
            }
        }
        generic_function = f.generics.empty() ? nullptr : &f;
        enclosing = &f;
        stmt(f.body.get());
        enclosing = nullptr;
        current_fn_span = {};
        result_storage.reset();
        generic_function = nullptr;
    }
};

void dead_items(const Unit& unit, UnitRules& rules,
                const std::unordered_set<const Function*>& conformance_fns) {
    const auto& index = rules.index;
    const Source& source = *unit.source;
    const auto has_external_use = [&](std::string_view name, Span item_span) {
        std::string_view short_name = name;
        if (const size_t dot = name.rfind('.'); dot != std::string_view::npos) {
            short_name = name.substr(dot + 1);
        }
        const auto it = index.code_words.find(short_name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& ref_span : it->second) {
            if (ref_span.end <= item_span.start || ref_span.start >= item_span.end) {
                return true;
            }
        }
        return false;
    };

    static constexpr std::initializer_list<std::string_view> kDeadWords = {
        "dead",   "unused",     "keep", "kept",  "future", "planned", "reserved", "debug",
        "helper", "diagnostic", "todo", "fixme", "test",   "ffi",     "abi",      "linker",
    };

    const auto check = [&](const auto& item, std::string_view kind, std::string_view keyword) {
        if (has_external_use(item.name, item.span) ||
            has_intentional_comment(source, index, item.span, "W0927", "dead_code", kDeadWords,
                                    item.doc)) {
            return;
        }
        Diagnostic d;
        d.message = "unused private " + std::string(kind) + " `" + item.name + "`";
        d.span = find_decl_name_span(source, item.span, item.name, keyword);
        rules.report(std::move(d), diagnostic_rules::unused_private_declaration,
                     rules.unused_private, item.span);
    };

    for (const auto& f : unit.module.functions) {
        if (f.public_symbol || f.package_only || f.name == "main" || f.name.empty() ||
            f.name[0] == '_' || f.name[0] == '$' || f.test || f.bench || f.panic_hook ||
            f.c_abi != Function::CAbi::None || !f.destructor_target.empty() ||
            f.conformance_statement.has_value() || !f.also_implements.empty() ||
            f.conformance_qualifier.has_value() || f.has_default_body || f.default_body_template ||
            f.closure || f.instance || f.builtin || f.async_body != nullptr || f.poisoned ||
            f.placeholder || f.partial_body || conformance_fns.contains(&f) ||
            unit.module.is_std_only(f.name) || unit.module.is_pkg_only(f.name)) {
            continue;
        }
        check(f, "function", "fn");
    }

    for (const auto& c : unit.module.constants) {
        if (c.public_symbol || c.name.empty() || c.name[0] == '_' || c.name[0] == '$' ||
            c.poisoned || c.placeholder || unit.module.is_std_only(c.name) ||
            unit.module.is_pkg_only(c.name)) {
            continue;
        }
        check(c, "constant", "const");
    }

    for (const auto& g : unit.module.globals) {
        if (g.public_symbol || g.c_extern || g.name.empty() || g.name[0] == '_' ||
            g.name[0] == '$' || g.poisoned || unit.module.is_std_only(g.name) ||
            unit.module.is_pkg_only(g.name)) {
            continue;
        }
        check(g, "global", g.is_static ? "static" : "");
    }
}

} // namespace

namespace {
// D1105: W0922, an explicit `import` whose binding the module never names. Conservative (no
// false positives): a binding counts as used when its name appears as a word anywhere after
// the import header (bodies, types, comments and doc links, string and interpolation text,
// and every inactive `@target` block, which the check never saw), except right after a `.`
// (a member), or when a method resolved through the imported module (an impl or conformance
// statement there, `Unit::implicit_import_uses`). `pub import` re-exports are never flagged.
// The scan runs only when linting, so builds pay nothing.
void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out);

void collect_linked_modules_expr(const Expr* e, std::unordered_set<std::string_view>& out) {
    if (!e) {
        return;
    }
    std::string_view link = e->link_name.str();
    for (const std::string_view prefix : {"crux_fn_", "crux_const_", "crux_static_"}) {
        if (link.starts_with(prefix)) {
            link.remove_prefix(prefix.size());
            if (const size_t dollar = link.find('$'); dollar != std::string_view::npos) {
                out.insert(link.substr(0, dollar));
            }
            break;
        }
    }
    collect_linked_modules_expr(e->count.get(), out);
    for (const auto& a : e->args) {
        collect_linked_modules_expr(a.get(), out);
    }
    for (const auto& arm : e->arms) {
        if (arm) {
            collect_linked_modules_expr(arm->guard.get(), out);
            collect_linked_modules_expr(arm->expr.get(), out);
            collect_linked_modules_stmt(arm->body.get(), out);
        }
    }
}

void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out) {
    if (!st) {
        return;
    }
    collect_linked_modules_expr(st->expr.get(), out);
    collect_linked_modules_expr(st->condition.get(), out);
    collect_linked_modules_expr(st->place.get(), out);
    collect_linked_modules_stmt(st->init.get(), out);
    collect_linked_modules_stmt(st->increment.get(), out);
    collect_linked_modules_stmt(st->body.get(), out);
    collect_linked_modules_stmt(st->otherwise.get(), out);
    for (const auto& s : st->statements) {
        collect_linked_modules_stmt(s.get(), out);
    }
}

// Adjacent parsed leaves belong to the same group only across plain whitespace
// and one comma. A nested group, an attribute or a comment breaks the run.
// Anchor removals on a named leaf so independent fixes never share a comma
// or empty a group, even when the project tool applies every fix together.
std::vector<Span> grouped_import_removals(std::string_view text, const std::vector<Import>& imports,
                                          const std::unordered_set<std::string_view>& named) {
    const auto leaf = [&](Span s) {
        return s.start < s.end && s.end <= text.size() && text[s.end - 1] != ';' &&
               text.substr(s.start, s.end - s.start).find('/') == std::string_view::npos;
    };
    const auto adjacent = [&](Span a, Span b) {
        if (a.end >= b.start || !leaf(b)) {
            return false;
        }
        const auto gap = text.substr(a.end, b.start - a.end);
        return gap.find_first_not_of(", \t\r\n") == std::string_view::npos &&
               std::ranges::count(gap, ',') == 1;
    };
    std::vector<Span> edits;
    for (size_t first = 0; first < imports.size();) {
        size_t end = first + 1;
        if (leaf(imports[first].span)) {
            while (end < imports.size() && adjacent(imports[end - 1].span, imports[end].span)) {
                ++end;
            }
        }
        if (end > first + 1) {
            size_t anchor = first;
            while (anchor < end && !named.contains(imports[anchor].alias)) {
                ++anchor;
            }
            if (anchor < end) {
                edits.resize(end);
                for (size_t i = first; i < anchor; ++i) {
                    edits[i] = {imports[i].span.start, imports[i + 1].span.start};
                }
                for (size_t i = anchor + 1; i < end; ++i) {
                    edits[i] = {imports[i - 1].span.end, imports[i].span.end};
                }
            }
        }
        first = end;
    }
    return edits;
}

void unused_imports(const Program& program, const Unit& unit, UnitRules& rules) {
    const auto& text = unit.source->text;
    const auto& imports = unit.module.imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto written = [&](const Import& import) {
        return !import.alias.empty() && import.alias.front() != '$' &&
               !import.alias.starts_with("__crux") && import.span.start < import.span.end &&
               import.span.end <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports) {
        if (written(import)) {
            header = std::max(header, import.span.end);
        }
    }
    if (header == 0) {
        return;
    }
    std::unordered_set<std::string_view> named;
    const std::string_view all(text);
    for (size_t i = header; i < all.size();) {
        if (!word_byte(all[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < all.size() && word_byte(all[i])) {
            ++i;
        }
        if (std::isdigit(static_cast<unsigned char>(all[start])) || all[start - 1] == '.') {
            continue;
        }
        named.insert(all.substr(start, i - start));
    }
    std::unordered_set<std::string_view> linked_modules;
    for (const auto& f : unit.module.functions) {
        if (!f.instance && !f.poisoned) {
            collect_linked_modules_stmt(f.body.get(), linked_modules);
        }
    }
    for (const auto& c : unit.module.constants) {
        collect_linked_modules_expr(c.expr.get(), linked_modules);
    }
    for (const auto& g : unit.module.globals) {
        collect_linked_modules_expr(g.initializer.get(), linked_modules);
    }
    const auto implicit = [&](size_t dependency) {
        const auto& dep_mod = program.units[dependency]->module;
        return linked_modules.contains(dep_mod.name) ||
               std::ranges::find(unit.implicit_import_uses, &dep_mod) !=
                   unit.implicit_import_uses.end();
    };
    const auto removals = grouped_import_removals(all, imports, named);
    for (size_t i = 0; i < imports.size(); ++i) {
        const auto& import = imports[i];
        if (import.public_symbol || !written(import) || named.contains(import.alias)) {
            continue;
        }
        if (const auto module = unit.imports.find(import.alias);
            module != unit.imports.end() &&
            (implicit(module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(
                 program.units[module->second]->module.functions,
                 [](const Function& f) { return f.c_abi == Function::CAbi::Export; }))) {
            continue;
        }
        if (const auto symbol = unit.imported_symbols.find(import.alias);
            symbol != unit.imported_symbols.end() && implicit(symbol->second.unit)) {
            continue;
        }
        // A bulk fix can also remove this import. Do not suggest introducing
        // a method if it depends on an import due to disappear.
        if (const auto module = unit.imports.find(import.alias); module != unit.imports.end()) {
            rules.unused_modules.push_back(program.units[module->second].get());
        }
        std::string spelled;
        for (const char c : import.path) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        Diagnostic d;
        d.message = "unused import `" + spelled + "`";
        if (import.alias != spelled.substr(spelled.rfind(':') + 1)) {
            d.message += " (as `" + import.alias + "`)";
        }
        d.span = import.span;
        if (all[import.span.end - 1] == ';') {
            d.fix = std::string{};
        } else if (i < removals.size() && removals[i].end != 0) {
            d.fix_range = removals[i];
            d.fix = std::string{};
        }
        // Grouped imports have leaf spans. Permit a directive on the import
        // declaration as well as one immediately above an individual leaf.
        Span declaration;
        if (!rules.exceptions.empty() && all[import.span.end - 1] != ';') {
            const auto& words = rules.index.code_words;
            if (auto found = words.find("import"); found != words.end()) {
                const auto& starts = found->second;
                const auto after =
                    std::upper_bound(starts.begin(), starts.end(), import.span.start,
                                     [](size_t pos, Span s) { return pos < s.start; });
                if (after != starts.begin()) {
                    declaration = *std::prev(after);
                }
            }
        }
        rules.report(std::move(d), diagnostic_rules::unused_import, rules.imports, import.span,
                     declaration);
    }
}

bool is_std_facade_unit(const Unit& unit) {
    const auto& m = unit.module;
    if (!m.functions.empty() || !m.synthesized_methods.empty() || !m.constants.empty() ||
        !m.aliases.empty() || !m.structures.empty() || !m.enumerations.empty() ||
        !m.globals.empty() || !m.interfaces.empty()) {
        return false;
    }
    return std::ranges::any_of(m.imports, [](const Import& imp) { return imp.public_symbol; });
}

std::string dotted_to_scoped(std::string_view dotted) {
    std::string out;
    out.reserve(dotted.size() + 8);
    for (const char c : dotted) {
        if (c == '.') {
            out += "::";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void std_facade_imports(const Unit& unit, const std::unordered_set<std::string_view>& facade_names,
                        const std::unordered_set<std::string_view>& unit_names,
                        std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    for (const auto& imp : unit.module.imports) {
        if (imp.alias.starts_with('$') || imp.span.start >= imp.span.end) {
            continue;
        }
        const std::string_view path(imp.path);
        std::string_view hit_facade;
        if (facade_names.contains(path)) {
            hit_facade = path;
        } else if (!unit_names.contains(path)) {
            if (const size_t dot = path.rfind('.'); dot != std::string_view::npos) {
                const std::string_view parent = path.substr(0, dot);
                if (facade_names.contains(parent)) {
                    hit_facade = parent;
                }
            }
        }
        if (hit_facade.empty()) {
            continue;
        }
        Diagnostic d;
        d.code = "W0922";
        d.message = "std module must import leaf modules directly instead of facade `" +
                    dotted_to_scoped(hit_facade) + "`";
        d.span = imp.span;
        d.location = unit.source->locate(d.span);
        out.push_back(std::move(d));
    }
}

Span marker_removal_span(std::string_view text, const ConformanceDecl& decl) {
    if (decl.statement && decl.statement_span.start < decl.statement_span.end &&
        decl.statement_span.end <= text.size()) {
        return decl.statement_span;
    }
    if (decl.span.start >= decl.span.end || decl.span.end > text.size()) {
        return {};
    }
    size_t after = decl.span.end;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
        ++after;
    }
    if (after < text.size() && text[after] == ',') {
        ++after;
        while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
            ++after;
        }
        return {decl.span.start, after};
    }
    size_t before = decl.span.start;
    while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t')) {
        --before;
    }
    if (before > 0 && text[before - 1] == ',') {
        --before;
        while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t')) {
            --before;
        }
        return {before, decl.span.end};
    }
    if (before >= 4 && text.substr(before - 4, 4) == "impl" &&
        (before == 4 || !word_byte(text[before - 5]))) {
        size_t start = before - 4;
        if (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t')) {
            --start;
        }
        return {start, decl.span.end};
    }
    return decl.span;
}

void unsafe_marker_safety(const Unit& unit, const SourceIndex& index,
                          const std::vector<Span>& merged_inactive, std::vector<Diagnostic>& out) {
    const auto& module = unit.module;
    const auto& source = *unit.source;
    auto is_span_inactive = [&](Span s) {
        if (s.start >= s.end || merged_inactive.empty()) {
            return false;
        }
        const auto it = std::upper_bound(merged_inactive.begin(), merged_inactive.end(), s.start,
                                         [](size_t pos, Span span) { return pos < span.start; });
        if (it == merged_inactive.begin()) {
            return false;
        }
        const Span prev = *(it - 1);
        return prev.start <= s.start && s.end <= prev.end;
    };
    for (const auto& decl : module.conformances) {
        if (decl.poisoned || decl.negated || !decl.unsafe_marker || is_span_inactive(decl.span)) {
            continue;
        }
        Span anchor = decl.target_span.start < decl.span.start ? decl.target_span : decl.span;
        Span owner_doc{};
        if (decl.owner && !decl.statement) {
            if (decl.owner_enumeration && *decl.owner < module.enumerations.size()) {
                owner_doc = module.enumerations[*decl.owner].doc;
                anchor = module.enumerations[*decl.owner].span;
            } else if (!decl.owner_enumeration && *decl.owner < module.structures.size()) {
                owner_doc = module.structures[*decl.owner].doc;
                anchor = module.structures[*decl.owner].span;
            }
        }
        const std::string target_name = decl.target.name.str();
        check_safety_target(source, index, anchor, {}, owner_doc, "unsafe-marker",
                            "untagged `impl unsafe " + decl.interface_type.name + "` on '" +
                                target_name + "'; add a `/// SAFETY(<class>): ...` comment",
                            out);
    }
}

void redundant_marker_overrides(const Unit& unit, std::vector<Diagnostic>& out) {
    const auto& module = unit.module;
    const auto& text = unit.source->text;
    for (const auto& decl : module.conformances) {
        if (decl.poisoned || decl.negated || !decl.unsafe_marker || decl.interface_type.args) {
            continue;
        }
        const std::string& path = decl.interface_type.name;
        if (path != "Share" && path != "Transfer" && path != "ReloadSafe") {
            continue;
        }
        const CapProp prop = path == "Share"      ? CapProp::Share
                             : path == "Transfer" ? CapProp::Transfer
                                                  : CapProp::ReloadSafe;
        const std::string target = decl.target.name.str();
        bool redundant = false;
        if (decl.owner && !decl.statement) {
            if (decl.owner_enumeration && *decl.owner < module.enumerations.size()) {
                redundant = marker_override_is_redundant(module.enumerations[*decl.owner], prop);
            } else if (!decl.owner_enumeration && *decl.owner < module.structures.size()) {
                redundant = marker_override_is_redundant(module.structures[*decl.owner], prop);
            }
        } else {
            for (const auto& s : module.structures) {
                if (s.name == target) {
                    redundant = marker_override_is_redundant(s, prop);
                    break;
                }
            }
            if (!redundant) {
                for (const auto& e : module.enumerations) {
                    if (e.name == target) {
                        redundant = marker_override_is_redundant(e, prop);
                        break;
                    }
                }
            }
        }
        if (!redundant) {
            continue;
        }
        const Span fix_span = marker_removal_span(text, decl);
        Diagnostic d;
        d.code = diagnostic_rules::capability_redundant_unsafe.code;
        d.message = "redundant `impl unsafe ";
        d.message += path;
        d.message += "` on '";
        d.message += target;
        d.message += "' (the type satisfies `";
        d.message += path;
        d.message += "` structurally)";
        d.span = fix_span.start < fix_span.end ? fix_span : decl.span;
        d.location = unit.source->locate(d.span);
        if (fix_span.start < fix_span.end) {
            d.fix = std::string{};
        }
        auto& facts = d.facts.emplace();
        facts.kind = diagnostic_rules::capability_redundant_unsafe.kind;
        facts.rule = diagnostic_rules::capability_redundant_unsafe.name;
        facts.operation = "declare-marker";
        facts.place = target;
        facts.notes.push_back("Remove `impl unsafe " + path +
                              "`; the marker is already satisfied structurally.");
        out.push_back(std::move(d));
    }
}
void check_redundant_from_unit(const Unit& unit, std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    const auto& source = *unit.source;
    const std::string& text = source.text;
    auto is_ident_start = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
    };
    auto is_ident_cont = [&](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return is_ident_start(c) || (u >= '0' && u <= '9');
    };
    auto find_from_removal_span = [&](const Function& f) -> std::optional<Span> {
        if (f.borrow_from.empty() || f.span.start >= f.span.end || f.span.end > text.size()) {
            return std::nullopt;
        }
        size_t limit = f.span.end;
        if (f.body && f.body->span.start > f.span.start && f.body->span.start <= f.span.end) {
            limit = f.body->span.start;
        }
        size_t pos = f.span.start;
        auto skip_ws_and_trivia = [&]() {
            while (pos < limit) {
                const char ch = text[pos];
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                    ++pos;
                    continue;
                }
                if (pos + 1 < limit && ch == '/' && text[pos + 1] == '/') {
                    pos += 2;
                    while (pos < limit && text[pos] != '\n') {
                        ++pos;
                    }
                    continue;
                }
                if (pos + 1 < limit && ch == '/' && text[pos + 1] == '*') {
                    pos += 2;
                    while (pos + 1 < limit && !(text[pos] == '*' && text[pos + 1] == '/')) {
                        ++pos;
                    }
                    pos = (pos + 1 < limit) ? (pos + 2) : limit;
                    continue;
                }
                break;
            }
        };
        auto skip_string_or_char = [&](char quote) {
            ++pos;
            while (pos < limit) {
                if (text[pos] == '\\' && pos + 1 < limit) {
                    pos += 2;
                    continue;
                }
                if (text[pos] == quote) {
                    ++pos;
                    break;
                }
                ++pos;
            }
        };

        // Locate `fn` at depth 0, then advance past its parameter list `(...)`.
        size_t depth = 0;
        bool seen_fn = false;
        bool in_params = false;
        bool after_params = false;
        while (pos < limit) {
            skip_ws_and_trivia();
            if (pos >= limit) {
                break;
            }
            const char c = text[pos];
            if (c == '"' || c == '\'') {
                skip_string_or_char(c);
                continue;
            }
            if (c == '(' || c == '[' || c == '{') {
                if (seen_fn && !in_params && !after_params && depth == 0 && c == '(') {
                    in_params = true;
                }
                ++depth;
                ++pos;
                continue;
            }
            if (c == ')' || c == ']' || c == '}') {
                if (depth > 0) {
                    --depth;
                    if (in_params && depth == 0 && c == ')') {
                        in_params = false;
                        after_params = true;
                        ++pos;
                        break;
                    }
                }
                ++pos;
                continue;
            }
            if (is_ident_start(c)) {
                const size_t start = pos;
                while (pos < limit && is_ident_cont(text[pos])) {
                    ++pos;
                }
                if (!seen_fn && depth == 0 && text.compare(start, pos - start, "fn") == 0) {
                    seen_fn = true;
                }
                continue;
            }
            ++pos;
        }
        if (!after_params) {
            return std::nullopt;
        }

        // Between `)` and `{`/`;`, find the top-level `from <borrow_from>` clause.
        depth = 0;
        std::optional<Span> found;
        while (pos < limit) {
            skip_ws_and_trivia();
            if (pos >= limit) {
                break;
            }
            const char c = text[pos];
            if (c == '"' || c == '\'') {
                skip_string_or_char(c);
                continue;
            }
            if (c == '(' || c == '[' || c == '{') {
                ++depth;
                ++pos;
                continue;
            }
            if (c == ')' || c == ']' || c == '}') {
                if (depth > 0) {
                    --depth;
                }
                ++pos;
                continue;
            }
            if (!is_ident_start(c)) {
                ++pos;
                continue;
            }
            const size_t kw_start = pos;
            while (pos < limit && is_ident_cont(text[pos])) {
                ++pos;
            }
            if (depth == 0 && text.compare(kw_start, pos - kw_start, "from") == 0) {
                const size_t saved = pos;
                skip_ws_and_trivia();
                if (pos < limit && is_ident_start(text[pos])) {
                    const size_t id_start = pos;
                    while (pos < limit && is_ident_cont(text[pos])) {
                        ++pos;
                    }
                    if (text.compare(id_start, pos - id_start, f.borrow_from) == 0) {
                        bool all_matched = true;
                        for (const auto& extra_name : f.borrow_from_more) {
                            skip_ws_and_trivia();
                            if (pos >= limit || text[pos] != ',') {
                                all_matched = false;
                                break;
                            }
                            ++pos;
                            skip_ws_and_trivia();
                            if (pos >= limit || !is_ident_start(text[pos])) {
                                all_matched = false;
                                break;
                            }
                            const size_t extra_start = pos;
                            while (pos < limit && is_ident_cont(text[pos])) {
                                ++pos;
                            }
                            if (text.compare(extra_start, pos - extra_start, extra_name) != 0) {
                                all_matched = false;
                                break;
                            }
                        }
                        if (all_matched) {
                            size_t rm_start = kw_start;
                            while (rm_start > f.span.start &&
                                   (text[rm_start - 1] == ' ' || text[rm_start - 1] == '\t')) {
                                --rm_start;
                            }
                            found = Span{rm_start, pos};
                            continue;
                        }
                    }
                }
                pos = saved;
            }
        }
        return found;
    };

    std::vector<std::pair<size_t, size_t>> seen_spans;
    auto check_fn = [&](const Function& f) {
        if (f.poisoned || f.placeholder || f.instance || f.async_body != nullptr ||
            f.default_body_template || f.default_template != nullptr ||
            f.dyn_interface != nullptr || !f.destructor_target.empty() || f.borrow_from.empty() ||
            !f.borrow_from_fields.empty() || !f.result.contains_borrow()) {
            return;
        }
        if (std::ranges::any_of(f.borrow_from_more, [](const std::string& name) {
                return name.find('.') != std::string::npos;
            })) {
            return;
        }
        std::vector<std::string> explicit_names;
        explicit_names.reserve(1 + f.borrow_from_more.size());
        explicit_names.push_back(f.borrow_from);
        explicit_names.insert(explicit_names.end(), f.borrow_from_more.begin(),
                              f.borrow_from_more.end());

        const bool has_borrowed_self = f.receiver && !f.parameters.empty() &&
                                       f.parameters[0].name == "self" &&
                                       f.parameters[0].type.contains_borrow();
        bool redundant = false;
        if (has_borrowed_self) {
            redundant = explicit_names.size() == 1 && explicit_names[0] == "self" &&
                        (!f.borrow_source || *f.borrow_source == 0);
        } else {
            std::vector<size_t> borrowed_indices;
            for (size_t idx = 0; idx < f.parameters.size(); ++idx) {
                if (f.parameters[idx].type.contains_borrow()) {
                    borrowed_indices.push_back(idx);
                }
            }
            if (explicit_names.size() == 1) {
                redundant = (borrowed_indices.size() == 1) &&
                            f.parameters[borrowed_indices[0]].name == f.borrow_from &&
                            (!f.borrow_source || *f.borrow_source == borrowed_indices[0]);
            } else if (!borrowed_indices.empty() &&
                       explicit_names.size() == borrowed_indices.size()) {
                // L-OWN.7 union default: multi-input `from a, b, ...` is redundant when the
                // explicit parameter set equals all borrowed inputs of `f`.
                std::set<size_t> expected_set(borrowed_indices.begin(), borrowed_indices.end());
                std::set<size_t> explicit_set;
                bool all_matched = true;
                for (const auto& name : explicit_names) {
                    bool matched = false;
                    for (const size_t bi : borrowed_indices) {
                        if (f.parameters[bi].name == name) {
                            explicit_set.insert(bi);
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) {
                        all_matched = false;
                        break;
                    }
                }
                redundant = all_matched && explicit_set == expected_set;
            }
        }
        if (!redundant) {
            return;
        }
        const auto rm = find_from_removal_span(f);
        if (!rm || rm->start >= rm->end) {
            return;
        }
        const auto key = std::pair<size_t, size_t>{rm->start, rm->end};
        if (std::find(seen_spans.begin(), seen_spans.end(), key) != seen_spans.end()) {
            return;
        }
        seen_spans.push_back(key);

        std::string clause = f.borrow_from;
        for (const auto& extra : f.borrow_from_more) {
            clause += ", ";
            clause += extra;
        }

        Diagnostic d;
        d.code = diagnostic_rules::borrow_redundant_from.code;
        d.message = "redundant `from " + clause + "` matches the default borrowed source";
        d.span = *rm;
        d.location = source.locate(d.span);
        d.fix = std::string{};
        auto& facts = d.facts.emplace();
        facts.kind = diagnostic_rules::borrow_redundant_from.kind;
        facts.rule = diagnostic_rules::borrow_redundant_from.name;
        facts.operation = "declare-source";
        facts.place = clause;
        facts.notes.push_back(
            "Remove `from " + clause + "`; this borrowed result already defaults to " +
            (f.borrow_from_more.empty() ? ("`" + clause + "`")
                                        : std::string("the union of all borrowed inputs")) +
            ".");
        out.push_back(std::move(d));
    };

    for (const auto& f : unit.module.functions) {
        check_fn(f);
    }
    for (const auto& iface : unit.module.interfaces) {
        if (!iface.poisoned && !iface.placeholder) {
            for (const auto& req : iface.requirements) {
                check_fn(req);
            }
        }
    }
}

bool type_mentions_param(const Type& t, std::string_view param_name,
                         const Program* program = nullptr) {
    if (t.form == Type::Parameter && t.name.str() == param_name) {
        return true;
    }
    if (t.element && type_mentions_param(*t.element, param_name, program)) {
        return true;
    }
    if (t.error && type_mentions_param(*t.error, param_name, program)) {
        return true;
    }
    if (t.params) {
        for (const auto& p_ty : *t.params) {
            if (type_mentions_param(p_ty, param_name, program)) {
                return true;
            }
        }
    }
    if (t.args) {
        for (const auto& arg : *t.args) {
            if (type_mentions_param(arg.type, param_name, program)) {
                return true;
            }
        }
    }
    if (program && t.form == Type::Named) {
        if (program->structures) {
            if (const auto it = program->structures->find(t.name);
                it != program->structures->end()) {
                if (it->second->tuple) {
                    for (const auto& f : it->second->fields) {
                        if (type_mentions_param(f.type, param_name, program)) {
                            return true;
                        }
                    }
                }
                for (const auto& arg : it->second->instance_args) {
                    if (type_mentions_param(arg, param_name, program)) {
                        return true;
                    }
                }
            }
        }
        if (program->enumerations) {
            if (const auto it = program->enumerations->find(t.name);
                it != program->enumerations->end()) {
                for (const auto& arg : it->second->instance_args) {
                    if (type_mentions_param(arg, param_name, program)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

std::optional<Span> find_generic_ref_span(const std::string& text, const GenericParam& gp) {
    if (gp.span.start == 0 || gp.span.start > text.size()) {
        return std::nullopt;
    }
    auto is_ident_cont = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
               u == '_';
    };
    size_t pos = gp.span.start;
    while (pos > 0 && (text[pos - 1] == ' ' || text[pos - 1] == '\t' || text[pos - 1] == '\r' ||
                       text[pos - 1] == '\n')) {
        --pos;
    }
    if (pos < 3 || text.compare(pos - 3, 3, "ref") != 0) {
        return std::nullopt;
    }
    const size_t ref_start = pos - 3;
    if (ref_start > 0 && is_ident_cont(text[ref_start - 1])) {
        return std::nullopt;
    }
    return Span{ref_start, gp.span.start};
}

std::optional<Span> find_fn_bound_token_span(const std::string& text, const GenericParam& gp,
                                             size_t limit, std::string_view expected) {
    if (gp.span.end >= limit || limit > text.size()) {
        return std::nullopt;
    }
    auto is_ident_start = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
    };
    auto is_ident_cont = [&](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return is_ident_start(c) || (u >= '0' && u <= '9');
    };
    size_t pos = gp.span.end;
    auto skip_trivia = [&]() {
        while (pos < limit) {
            const char ch = text[pos];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                ++pos;
                continue;
            }
            if (pos + 1 < limit && ch == '/' && text[pos + 1] == '/') {
                pos += 2;
                while (pos < limit && text[pos] != '\n') {
                    ++pos;
                }
                continue;
            }
            if (pos + 1 < limit && ch == '/' && text[pos + 1] == '*') {
                pos += 2;
                while (pos + 1 < limit && !(text[pos] == '*' && text[pos + 1] == '/')) {
                    ++pos;
                }
                pos = (pos + 1 < limit) ? (pos + 2) : limit;
                continue;
            }
            break;
        }
    };
    skip_trivia();
    if (pos >= limit || text[pos] != ':') {
        return std::nullopt;
    }
    ++pos;

    size_t paren_depth = 0;
    size_t bracket_depth = 0;
    size_t angle_depth = 0;
    while (pos < limit) {
        skip_trivia();
        if (pos >= limit) {
            break;
        }
        const char ch = text[pos];
        if (ch == '"' || ch == '\'') {
            const char quote = ch;
            ++pos;
            while (pos < limit) {
                if (text[pos] == '\\' && pos + 1 < limit) {
                    pos += 2;
                    continue;
                }
                if (text[pos] == quote) {
                    ++pos;
                    break;
                }
                ++pos;
            }
            continue;
        }
        if (paren_depth == 0 && bracket_depth == 0 && angle_depth == 0 &&
            (ch == ',' || ch == '=' || ch == '>' || ch == ')')) {
            break;
        }
        if (ch == '(') {
            ++paren_depth;
            ++pos;
            continue;
        }
        if (ch == ')') {
            if (paren_depth > 0) {
                --paren_depth;
            }
            ++pos;
            continue;
        }
        if (ch == '[') {
            ++bracket_depth;
            ++pos;
            continue;
        }
        if (ch == ']') {
            if (bracket_depth > 0) {
                --bracket_depth;
            }
            ++pos;
            continue;
        }
        if (ch == '<') {
            ++angle_depth;
            ++pos;
            continue;
        }
        if (ch == '>') {
            if (angle_depth > 0) {
                --angle_depth;
            }
            ++pos;
            continue;
        }
        if (is_ident_start(ch)) {
            const size_t id_start = pos;
            while (pos < limit && is_ident_cont(text[pos])) {
                ++pos;
            }
            if (paren_depth == 0 && bracket_depth == 0 && angle_depth == 0 &&
                text.compare(id_start, pos - id_start, expected) == 0) {
                const size_t id_end = pos;
                skip_trivia();
                if (pos < limit && text[pos] == '(') {
                    return Span{id_start, id_end};
                }
            }
            continue;
        }
        ++pos;
    }
    return std::nullopt;
}

void check_callable_hygiene_unit(const Program& program, const Unit& unit,
                                 std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    const auto& source = *unit.source;
    const std::string& text = source.text;
    std::vector<std::pair<size_t, size_t>> seen_ref_spans;
    auto check_redundant_fn_ref = [&](const std::vector<GenericParam>& generics, size_t start_idx,
                                      const Type& result) {
        for (size_t gp_idx = start_idx; gp_idx < generics.size(); ++gp_idx) {
            const auto& gp = generics[gp_idx];
            if (!gp.ref || (!gp.fn_bound && !gp.fn_signature) || gp.transfer_bound ||
                type_mentions_param(result, gp.name, &program)) {
                continue;
            }
            const auto rm = find_generic_ref_span(text, gp);
            if (!rm || rm->start >= rm->end) {
                continue;
            }
            const auto key = std::pair<size_t, size_t>{rm->start, rm->end};
            if (std::find(seen_ref_spans.begin(), seen_ref_spans.end(), key) !=
                seen_ref_spans.end()) {
                continue;
            }
            seen_ref_spans.push_back(key);

            Diagnostic d;
            d.code = diagnostic_rules::callable_redundant_ref.code;
            d.message = "redundant `ref` on `" + gp.name + "`: `Fn` bounds imply `ref`";
            d.span = *rm;
            d.location = source.locate(d.span);
            d.fix = std::string{};
            auto& facts = d.facts.emplace();
            facts.kind = diagnostic_rules::callable_redundant_ref.kind;
            facts.rule = diagnostic_rules::callable_redundant_ref.name;
            facts.operation = "declare-bound";
            facts.place = gp.name;
            facts.notes.push_back(
                "Remove `ref`; callable bounds without `+ Transfer` already allow borrowed "
                "captures.");
            out.push_back(std::move(d));
        }
    };

    auto sat_add = [](uint8_t a, uint8_t b) -> uint8_t {
        const unsigned sum = static_cast<unsigned>(a) + static_cast<unsigned>(b);
        return sum >= 2U ? uint8_t{2} : static_cast<uint8_t>(sum);
    };

    struct FlowResult {
        uint8_t fallthrough = 0;
        uint8_t exit_calls = 0;
        bool exits = false;
        uint8_t max_calls() const {
            return std::max(fallthrough, exit_calls);
        }
    };

    for (const auto& f : unit.module.functions) {
        if (f.poisoned || f.placeholder || f.instance || f.async_body != nullptr ||
            f.default_body_template || f.default_template != nullptr ||
            f.dyn_interface != nullptr || f.builtin || f.summary_skipped || f.partial_body) {
            continue;
        }
        check_redundant_fn_ref(f.generics, f.owner_generics, f.result);
        if (!f.body) {
            continue;
        }
        const size_t decl_limit =
            (f.body->span.start > f.span.start && f.body->span.start <= f.span.end)
                ? f.body->span.start
                : f.span.end;

        for (size_t gp_idx = f.owner_generics; gp_idx < f.generics.size(); ++gp_idx) {
            const auto& gp = f.generics[gp_idx];
            if ((!gp.fn_bound && !gp.fn_signature) || gp.fn_bound_once || gp.share_bound ||
                gp.copy_bound || gp.plain_bound || !gp.interfaces.empty() ||
                type_mentions_param(f.result, gp.name, &program)) {
                continue;
            }
            std::optional<size_t> matching_param;
            bool ineligible = false;
            bool by_value = false;
            bool mut_ref = false;
            for (size_t p_idx = 0; p_idx < f.parameters.size(); ++p_idx) {
                const auto& param = f.parameters[p_idx];
                if (!type_mentions_param(param.type, gp.name)) {
                    continue;
                }
                if (matching_param.has_value()) {
                    ineligible = true;
                    break;
                }
                if (param.type.form == Type::Parameter && param.type.name.str() == gp.name) {
                    by_value = true;
                } else if (param.type.form == Type::MutableReference && param.type.element &&
                           param.type.element->form == Type::Parameter &&
                           param.type.element->name.str() == gp.name) {
                    mut_ref = true;
                } else {
                    ineligible = true;
                    break;
                }
                matching_param = p_idx;
            }
            if (ineligible || !matching_param.has_value()) {
                continue;
            }
            const Parameter& target_param = f.parameters[*matching_param];
            auto is_target_expr = [&](const Expr& ex) {
                if (ex.kind != Expr::Name) {
                    return false;
                }
                if (target_param.symbol >= 0 && ex.symbol >= 0) {
                    return ex.symbol == target_param.symbol;
                }
                return ex.text == target_param.name;
            };
            auto is_direct_bound_callee = [&](const Expr* arg0) -> bool {
                if (!arg0) {
                    return false;
                }
                const Expr* inner = arg0;
                if ((inner->kind == Expr::Borrow || inner->kind == Expr::Move) &&
                    inner->args.size() == 1) {
                    inner = inner->args[0].get();
                    if (mut_ref && inner && inner->kind == Expr::Dereference &&
                        inner->args.size() == 1) {
                        inner = inner->args[0].get();
                    }
                }
                return inner && is_target_expr(*inner);
            };

            bool safe_usage = true;
            std::function<FlowResult(const Stmt*)> stmt_calls;
            auto expr_calls = [&](auto& self, const Expr* e) -> uint8_t {
                if (!e || !safe_usage) {
                    return 0;
                }
                if (e->kind == Expr::Name && is_target_expr(*e)) {
                    safe_usage = false;
                    return 0;
                }
                if (e->kind == Expr::Call && e->link_name == closure_bound_call &&
                    !e->args.empty() && is_direct_bound_callee(e->args[0].get())) {
                    uint8_t total = 1;
                    for (size_t a_idx = 1; a_idx < e->args.size(); ++a_idx) {
                        total = sat_add(total, self(self, e->args[a_idx].get()));
                    }
                    total = sat_add(total, self(self, e->count.get()));
                    return total;
                }
                if (e->kind == Expr::Match) {
                    uint8_t total = 0;
                    total = sat_add(total, self(self, e->count.get()));
                    for (const auto& arg : e->args) {
                        total = sat_add(total, self(self, arg.get()));
                    }
                    uint8_t prior_guards = 0;
                    uint8_t arm_max = 0;
                    for (const auto& arm : e->arms) {
                        if (!arm) {
                            continue;
                        }
                        const uint8_t guard_c = self(self, arm->guard.get());
                        const uint8_t body_c = sat_add(
                            self(self, arm->expr.get()),
                            arm->body ? stmt_calls(arm->body.get()).max_calls() : uint8_t{0});
                        const uint8_t arm_total = sat_add(prior_guards, sat_add(guard_c, body_c));
                        arm_max = std::max(arm_max, arm_total);
                        prior_guards = sat_add(prior_guards, guard_c);
                    }
                    arm_max = std::max(arm_max, prior_guards);
                    return sat_add(total, arm_max);
                }
                uint8_t total = self(self, e->count.get());
                for (const auto& arg : e->args) {
                    total = sat_add(total, self(self, arg.get()));
                }
                for (const auto& arm : e->arms) {
                    if (arm) {
                        total = sat_add(total, self(self, arm->guard.get()));
                        total = sat_add(total, self(self, arm->expr.get()));
                    }
                }
                return total;
            };

            stmt_calls = [&](const Stmt* st) -> FlowResult {
                if (!st || !safe_usage) {
                    return {};
                }
                if (st->kind == Stmt::Block) {
                    FlowResult acc;
                    for (const auto& sub : st->statements) {
                        if (acc.exits || !safe_usage) {
                            break;
                        }
                        const FlowResult step = stmt_calls(sub.get());
                        acc.exit_calls =
                            std::max(acc.exit_calls, sat_add(acc.fallthrough, step.exit_calls));
                        acc.fallthrough = sat_add(acc.fallthrough, step.fallthrough);
                        acc.exits = step.exits;
                    }
                    if (acc.exits) {
                        acc.fallthrough = 0;
                    }
                    return acc;
                }
                if (st->kind == Stmt::If || st->kind == Stmt::IfLet) {
                    const uint8_t cond_c = expr_calls(expr_calls, st->condition.get());
                    const FlowResult t = stmt_calls(st->body.get());
                    const FlowResult oth =
                        st->otherwise ? stmt_calls(st->otherwise.get()) : FlowResult{};
                    const bool all_exits = t.exits && oth.exits;
                    uint8_t exit_c = 0;
                    if (t.exits || t.exit_calls > 0) {
                        exit_c = std::max(exit_c, sat_add(cond_c, t.exit_calls));
                    }
                    if (oth.exits || oth.exit_calls > 0) {
                        exit_c = std::max(exit_c, sat_add(cond_c, oth.exit_calls));
                    }
                    const uint8_t branch_fall = std::max(t.exits ? uint8_t{0} : t.fallthrough,
                                                         oth.exits ? uint8_t{0} : oth.fallthrough);
                    const uint8_t fall_c = all_exits ? uint8_t{0} : sat_add(cond_c, branch_fall);
                    return {fall_c, exit_c, all_exits};
                }
                if (st->kind == Stmt::While || st->kind == Stmt::For ||
                    st->kind == Stmt::ConstFor) {
                    const FlowResult init_r = stmt_calls(st->init.get());
                    const uint8_t loop_c =
                        sat_add(expr_calls(expr_calls, st->condition.get()),
                                sat_add(stmt_calls(st->increment.get()).max_calls(),
                                        stmt_calls(st->body.get()).max_calls()));
                    if (init_r.exits) {
                        return {0, init_r.exit_calls, true};
                    }
                    const uint8_t max_loop = loop_c > 0 ? uint8_t{2} : init_r.fallthrough;
                    return {max_loop, init_r.exit_calls, false};
                }
                uint8_t total = expr_calls(expr_calls, st->expr.get());
                total = sat_add(total, expr_calls(expr_calls, st->condition.get()));
                total = sat_add(total, expr_calls(expr_calls, st->place.get()));
                total = sat_add(total, stmt_calls(st->body.get()).max_calls());
                total = sat_add(total, stmt_calls(st->otherwise.get()).max_calls());
                for (const auto& sub : st->statements) {
                    total = sat_add(total, stmt_calls(sub.get()).max_calls());
                }
                if (st->kind == Stmt::Return || st->kind == Stmt::Break ||
                    st->kind == Stmt::Continue) {
                    return {0, total, true};
                }
                return {total, 0, false};
            };

            const FlowResult body_flow = stmt_calls(f.body.get());
            const uint8_t total_calls = body_flow.max_calls();
            if (!safe_usage || total_calls == 0) {
                continue;
            }
            std::string target_kind;
            bool fix_safe = false;
            if (total_calls == 1 && by_value) {
                target_kind = "FnOnce";
                fix_safe = true;
            } else if (!gp.fn_bound_mutable) {
                target_kind = "FnMut";
                fix_safe = target_param.mutable_binding || mut_ref;
            } else {
                continue;
            }

            const std::string current_kind = gp.fn_bound_mutable ? "FnMut" : "Fn";
            const auto bound_span = find_fn_bound_token_span(text, gp, decl_limit, current_kind);
            if (!bound_span) {
                continue;
            }
            const std::string display_param =
                gp.name.starts_with("$Fn") ? target_param.name : gp.name;

            Diagnostic d;
            d.code = diagnostic_rules::callable_stricter_bound.code;
            d.message = "callable bound `";
            d.message += current_kind;
            d.message += "` on `";
            d.message += display_param;
            d.message += "` is stricter than needed; `";
            d.message += target_kind;
            d.message += "` suffices";
            d.span = *bound_span;
            d.location = source.locate(d.span);
            if (fix_safe) {
                d.fix = target_kind;
            }
            auto& facts = d.facts.emplace();
            facts.kind = diagnostic_rules::callable_stricter_bound.kind;
            facts.rule = diagnostic_rules::callable_stricter_bound.name;
            facts.operation = "declare-bound";
            facts.place = display_param;
            std::string note = "Relax `";
            note += current_kind;
            note += "` to `";
            note += target_kind;
            note += '`';
            if (fix_safe) {
                note += '.';
            } else {
                note += " (with `var ";
                note += target_param.name;
                note += "` or `&mut ";
                note += gp.name;
                note += "`).";
            }
            facts.notes.push_back(std::move(note));
            out.push_back(std::move(d));
        }
    }
}
void check_deref_shadow_unit(const Program& program, const Unit& unit,
                             const std::unordered_set<const Function*>& conformance_fns,
                             std::vector<Diagnostic>& out) {
    const Interface* deref_iface = program.lang_interface(LangItem::Deref);
    const Interface* deref_mut_iface = program.lang_interface(LangItem::DerefMut);
    if (!deref_iface && !deref_mut_iface) {
        return;
    }
    const Source& source = *unit.source;
    const auto resolve_target = [&](const std::string& key) -> std::optional<Type> {
        for (const Interface* iface : {deref_iface, deref_mut_iface}) {
            if (!iface) {
                continue;
            }
            if (const auto it = program.associated_types.find({iface, key});
                it != program.associated_types.end()) {
                if (const auto tit = it->second.find("Target"); tit != it->second.end()) {
                    return tit->second;
                }
            }
        }
        return std::nullopt;
    };
    const auto collect_target_members = [&](const Structure& owner_st, const Type& root_target) {
        std::unordered_map<std::string, std::string> members;
        std::unordered_set<std::string> visited;
        Type cur = root_target;
        for (size_t hop = 0; hop < 8; ++hop) {
            while (cur.reference() || cur.form == Type::Owner) {
                cur = *cur.element;
            }
            if (cur.form == Type::Parameter) {
                for (const auto& gp : owner_st.generics) {
                    if (gp.name == cur.name.str()) {
                        for (const auto& [_, iface] : gp.interfaces) {
                            if (iface) {
                                for (const auto& req : iface->requirements) {
                                    members.try_emplace(req.name, iface->name);
                                }
                            }
                        }
                    }
                }
                break;
            }
            if (cur.form != Type::Named || !visited.insert(cur.name.str()).second) {
                break;
            }
            if (program.structures) {
                if (const auto sit = program.structures->find(cur.name);
                    sit != program.structures->end()) {
                    const Structure* st = sit->second;
                    const Structure* base_st = st->instance_of ? st->instance_of : st;
                    for (const auto& f : st->fields) {
                        members.try_emplace(f.name, base_st->name);
                    }
                    const std::string prefix = base_st->name + '.';
                    for (const auto& u : program.units) {
                        if (!u || u->module.name != base_st->module_name) {
                            continue;
                        }
                        for (const auto& fn : u->module.functions) {
                            if (fn.receiver && fn.name.starts_with(prefix) &&
                                !fn.conformance_qualifier && !conformance_fns.contains(&fn)) {
                                members.try_emplace(fn.name.substr(prefix.size()), base_st->name);
                            }
                        }
                    }
                    for (const auto* table :
                         {st->interface_methods.get(),
                          base_st != st ? base_st->interface_methods.get() : nullptr}) {
                        if (table) {
                            for (const auto& [mname, _] : *table) {
                                members.try_emplace(mname, base_st->name);
                            }
                        }
                    }
                    const auto next = resolve_target(base_st->type.name.str());
                    if (!next) {
                        break;
                    }
                    cur = *next;
                    continue;
                }
            }
            break;
        }
        return members;
    };
    const auto emit_shadow = [&](Span span, const std::string& outer_name,
                                 const std::string& member_name, const std::string& target_name,
                                 bool is_method) {
        Diagnostic d;
        d.code = diagnostic_rules::shadow_deref_member.code;
        d.message = std::string(is_method ? "method `" : "field `") + outer_name + '.' +
                    member_name + "` shadows `" + target_name + '.' + member_name +
                    "` through deref; the outer member wins";
        d.span = span;
        d.location = source.locate(span);
        auto& facts = d.facts.emplace();
        facts.kind = diagnostic_rules::shadow_deref_member.kind;
        facts.rule = diagnostic_rules::shadow_deref_member.name;
        facts.operation = is_method ? "declare-method" : "declare-field";
        facts.place = outer_name + '.' + member_name;
        facts.notes.push_back("Rename the outer member if forwarding through deref was intended.");
        out.push_back(std::move(d));
    };
    for (const auto& st : unit.module.structures) {
        if (st.poisoned || st.closure || st.tuple || st.instance_of) {
            continue;
        }
        const auto target_opt = resolve_target(st.type.name.str());
        if (!target_opt) {
            continue;
        }
        const auto target_members = collect_target_members(st, *target_opt);
        if (target_members.empty()) {
            continue;
        }
        for (const auto& f : st.fields) {
            if (const auto hit = target_members.find(f.name); hit != target_members.end()) {
                emit_shadow(f.span, st.name, f.name, hit->second, false);
            }
        }
        const std::string prefix = st.name + '.';
        for (const auto& f : unit.module.functions) {
            if (!f.receiver || !f.name.starts_with(prefix) || f.poisoned ||
                f.conformance_statement.has_value() || f.conformance_qualifier.has_value() ||
                !f.also_implements.empty() || conformance_fns.contains(&f)) {
                continue;
            }
            const std::string mname = f.name.substr(prefix.size());
            if (const auto hit = target_members.find(mname); hit != target_members.end()) {
                emit_shadow(find_decl_name_span(source, f.span, f.name, "fn"), st.name, mname,
                            hit->second, true);
            }
        }
    }
}
} // namespace
std::vector<Diagnostic> lint(const Program& program, const Source* only, bool check_format) {
    return lint_with_policy(program, only, check_format, nullptr);
}

std::vector<Diagnostic> lint_with_policy(const Program& program, const Source* only,
                                         bool check_format, const SourcePlan* plan,
                                         std::string_view generated_tree) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    LintTargets targets;
    LintResolver resolver(plan ? plan->packages.at(plan->entry_package).root
                               : std::filesystem::path{},
                          generated_tree);
    const auto& package = program.units[0]->package_id;
    std::unordered_set<const Function*> conformance_fns;
    for (const auto& entry : program.conformance_methods) {
        if (entry.second.first) {
            conformance_fns.insert(entry.second.first);
        }
    }
    std::unordered_set<std::string_view> unit_names;
    std::unordered_set<std::string_view> facade_names;
    for (const auto& u : program.units) {
        unit_names.insert(u->module.name);
        if ((u->shipped_std || u->module.name == "std" || u->module.name.starts_with("std.")) &&
            is_std_facade_unit(*u)) {
            facade_names.insert(u->module.name);
        }
    }
    const bool std_safety_lint = AgniEnv("STD_SAFETY_LINT") == std::optional<std::string>("1") ||
                                 AgniEnv("STD_SAFETY_LINT") == std::optional<std::string>("error");
    for (const auto& unit : program.units) {
        if (unit->package_id != package || (only && unit->source != only) ||
            (unit->shipped_std && !program.units[0]->shipped_std)) {
            continue;
        }
        const bool is_std_unit = unit->shipped_std || unit->module.name == "std" ||
                                 unit->module.name.starts_with("std.");
        const bool check_safety = !is_std_unit || std_safety_lint;
        const LintPolicy& policy = resolver.resolve(unit->source->path);
        if (check_format && !policy.generated) {
            check_lint_format(*unit->source, policy, out);
        }
        SourceIndex index;
        index.structured = policy.configured;
        scan_source(*unit->source, index);
        UnitRules rules{policy, *unit->source, index, out};
        rules.directives();
        const std::vector<Span> merged_inactive = merge_inactive_spans(unit->inactive_spans);
        if (rules.imports != LintLevel::Off) {
            unused_imports(program, *unit, rules);
        }
        Linter linter{targets,         rules, *unit, program, *unit->source, index, conformance_fns,
                      merged_inactive, out,   {},    {},      check_safety};
        for (auto& f : unit->module.functions) {
            linter.check_function(f);
        }
        for (const auto& c : unit->module.constants) {
            linter.lambda(c.expr.get(), c.span);
        }
        for (const auto& g : unit->module.globals) {
            linter.lambda(g.initializer.get(), g.span);
        }

        if ((unit->shipped_std || unit->module.name == "std" ||
             unit->module.name.starts_with("std.")) &&
            !facade_names.contains(unit->module.name)) {
            std_facade_imports(*unit, facade_names, unit_names, out);
        }
        if (rules.unused_private != LintLevel::Off) {
            dead_items(*unit, rules, conformance_fns);
        }
        rules.finish();
        redundant_marker_overrides(*unit, out);
        check_redundant_from_unit(*unit, out);
        check_callable_hygiene_unit(program, *unit, out);
        check_deref_shadow_unit(program, *unit, conformance_fns, out);
        if (check_safety) {
            unsafe_marker_safety(*unit, index, merged_inactive, out);
        }
    }
    return out;
}

} // namespace crux
