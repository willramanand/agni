#include "syntax/parser_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "annotations.hpp"
#include "diagnostic_rules.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

int Parser::precedence(const std::string& op) {
        if (op == "??") {
            return 1;
        }
        if (op == "||") {
            return 2;
        }
        if (op == "&&") {
            return 3;
        }
        if (op == "|") {
            return 4;
        }
        if (op == "^") {
            return 5;
        }
        if (op == "&") {
            return 6;
        }
        if (op == "==" || op == "!=") {
            return 7;
        }
        if (op == "<" || op == "<=" || op == ">" || op == ">=") {
            return 8;
        }
        if (op == "<<" || op == ">>") {
            return 9;
        }
        if (op == "+" || op == "-" || op == "+%" || op == "-%") {
            return 10;
        }
        if (op == "*" || op == "/" || op == "%" || op == "*%") {
            return 11;
        }
        return 0;
    }

void Parser::initializer(Expr& e) {
        mark_previous(SyntaxLayout::List);
        e.kind = Expr::Initializer;
        if (!at("}")) {
            do {
                if (at("..")) { // RF1.a (D1026): `{ a: 1, .. }` = the rest take defaults
                    take();
                    e.rest_defaults = true;
                    break;
                }
                e.field_names.push_back(identifier().text);
                need(":");
                e.args.push_back(expr());
            } while (eat(",") && !at("}"));
        }
        e.span.end = need("}").span.end;
        tree_limit(e);
    }

E Parser::synthetic(Expr::Kind kind, std::string text, Span span) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = span;
        return e;
    }

S Parser::hidden_binding(std::string_view name, bool mutable_binding, E value, Span span) {
        auto st = make_stmt();
        st->kind = Stmt::Binding;
        st->name = name;
        st->mutable_binding = mutable_binding;
        st->expr = std::move(value);
        st->span = span;
        return st;
    }

E Parser::if_expression(const Token& t) {
        Guard guard(*this);
        auto match = make_expr();
        match->kind = Expr::Match;
        match->text = "if";
        match->span.start = t.span.start;
        auto then = make_match_arm();
        const size_t outer_locals = local_names.size();
        if (eat("let")) {
            then->span.start = peek().span.start;
            match->text = "if let";
            if (let_name_form()) {
                // D1120: `if let name = optional { a } else { b }`: the then arm binds the
                // payload as its one binding, with no pattern (checker if_let_name).
                then->bindings.push_back(identifier().text);
            } else {
                match_pattern(*then);
            }
            need("=");
            match->args.push_back(expr(1, false));
            local_names.insert(local_names.end(), then->bindings.begin(), then->bindings.end());
        } else {
            match->args.push_back(expr(1, false));
            then->span.start = peek().span.start;
        }
        if_arm(*then);
        local_names.resize(outer_locals);
        auto otherwise = make_match_arm();
        otherwise->wildcard = true;
        if (!at("else")) {
            fail_note("E0003", "an `if` expression needs an `else` arm", peek().span,
                      "its value is needed whichever way the condition goes: `if c { a } else "
                      "{ b }`; a statement `if (c) { .. }` (at the start of a statement) needs "
                      "no `else`");
        }
        otherwise->span.start = take().span.start;
        if (at("if")) {
            const auto word = take();
            otherwise->expr = if_expression(word);
            tree_limit(*otherwise->expr);
            otherwise->span.end = otherwise->expr->span.end;
        } else {
            if_arm(*otherwise);
        }
        match->arms.push_back(std::move(then));
        match->arms.push_back(std::move(otherwise));
        match->span.end = ts[pos - 1].span.end;
        return match;
    }

std::vector<MatchValuePattern> Parser::parse_value_patterns() {
        std::vector<MatchValuePattern> list;
        do {
            MatchValuePattern pattern;
            pattern.span.start = peek().span.start;
            pattern.low = pattern_literal();
            if (eat("..")) {
                pattern.exclusive = true;
                pattern.high = pattern_literal();
            } else if (eat("..=")) {
                pattern.high = pattern_literal();
            }
            pattern.span.end = ts[pos - 1].span.end;
            list.push_back(std::move(pattern));
        } while (eat("|"));
        return list;
    }

std::shared_ptr<MatchPattern> Parser::parse_match_pattern(std::vector<std::string>& out_bindings) {
        Guard guard(*this);
        auto p = std::make_shared<MatchPattern>();
        if (eat("_")) {
            p->kind = MatchPattern::Kind::Wildcard;
            p->span = ts[pos - 1].span;
            return p;
        }
        if (eat("true") || eat("false")) {
            p->kind = MatchPattern::Kind::Bool;
            p->span = ts[pos - 1].span;
            p->bool_val = ts[pos - 1].text == "true";
            return p;
        }
        if (at("-") || peek().kind == Token::Number || peek().kind == Token::Char) {
            p->kind = MatchPattern::Kind::Value;
            p->span.start = peek().span.start;
            p->values = parse_value_patterns();
            p->span.end = ts[pos - 1].span.end;
            return p;
        }
        if (at("(")) {
            p->kind = MatchPattern::Kind::Tuple;
            const auto opening = need("(");
            mark(opening, SyntaxLayout::List);
            if (at(")")) {
                s.fail("E0003", "a tuple pattern needs at least 2 elements",
                       Span{opening.span.start, peek().span.end});
            }
            while (!at(")")) {
                if (eat("..")) {
                    p->rest = true;
                    if (eat(",") && !at(")")) {
                        s.fail("E0003", "'..' must be the last element of a tuple pattern",
                               peek().span);
                    }
                    break;
                }
                const size_t idx = p->arity++;
                auto sub = parse_match_pattern(out_bindings);
                p->entries.push_back(MatchPattern::Entry{std::to_string(idx), sub->span, sub});
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need(")");
            p->span = {opening.span.start, closing.span.end};
            if (p->arity == 0) {
                s.fail("E0003", "expected a match pattern instead of '(..)'", p->span);
            }
            if (p->arity == 1 && !p->rest) {
                s.fail("E0003",
                       "a single-element tuple pattern is not valid (tuples have at least 2 "
                       "elements)",
                       p->span);
            }
            return p;
        }
        if (at("{") || typed_struct_pattern_follows()) {
            p->kind = MatchPattern::Kind::Struct;
            p->span.start = peek().span.start;
            if (!at("{")) {
                p->struct_type = type();
            }
            const auto opening = need("{");
            mark(opening, SyntaxLayout::List);
            while (!at("}")) {
                if (eat("..")) {
                    p->rest = true;
                    if (eat(",") && !at("}")) {
                        s.fail("E0003", "'..' must be the last item in a struct pattern",
                               peek().span);
                    }
                    break;
                }
                if (at("var")) {
                    s.fail("E0003", "match bindings are immutable (omit `var`)", peek().span);
                }
                const auto field = identifier();
                if (eat(":")) {
                    auto sub = parse_match_pattern(out_bindings);
                    p->entries.push_back(MatchPattern::Entry{field.text, field.span, sub});
                } else {
                    auto leaf = std::make_shared<MatchPattern>();
                    leaf->kind = MatchPattern::Kind::Binding;
                    leaf->span = field.span;
                    leaf->name = field.text;
                    out_bindings.push_back(field.text);
                    p->entries.push_back(MatchPattern::Entry{field.text, field.span, leaf});
                }
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need("}");
            p->span.end = closing.span.end;
            return p;
        }
        if (result_pattern_follows()) {
            // `ok(p)` / `err(p)` / `ok()`: the payload is the variant's one `payload` field.
            p->kind = MatchPattern::Kind::Variant;
            const auto word = take();
            p->span.start = word.span.start;
            p->name = word.text;
            mark(need("("), SyntaxLayout::Tight);
            if (!at(")")) {
                auto sub = parse_match_pattern(out_bindings);
                p->entries.push_back(MatchPattern::Entry{"payload", sub->span, sub});
            }
            p->span.end = need(")").span.end;
            return p;
        }
        if (at(".")) {
            // `.v` / `.v { f, f: p }`: the same payload forms as a variant arm (D-C221).
            p->kind = MatchPattern::Kind::Variant;
            const auto dot = need(".");
            mark(dot, SyntaxLayout::Prefix);
            p->span.start = dot.span.start;
            const auto name = identifier();
            p->name = '.' + name.text;
            p->span.end = name.span.end;
            if (eat("{")) {
                mark_previous(SyntaxLayout::List);
                while (!at("}")) {
                    const auto field = identifier();
                    if (eat(":")) {
                        auto sub = parse_match_pattern(out_bindings);
                        p->entries.push_back(MatchPattern::Entry{field.text, field.span, sub});
                    } else {
                        auto leaf = std::make_shared<MatchPattern>();
                        leaf->kind = MatchPattern::Kind::Binding;
                        leaf->span = field.span;
                        leaf->name = field.text;
                        out_bindings.push_back(field.text);
                        p->entries.push_back(MatchPattern::Entry{field.text, field.span, leaf});
                    }
                    if (!eat(",")) {
                        break;
                    }
                }
                p->span.end = need("}").span.end;
            }
            return p;
        }
        if (at("var")) {
            s.fail("E0003", "match bindings are immutable (omit `var`)", peek().span);
        }
        const auto id = identifier();
        if (id.text == "_") {
            p->kind = MatchPattern::Kind::Wildcard;
            p->span = id.span;
            return p;
        }
        p->kind = MatchPattern::Kind::Binding;
        p->span = id.span;
        p->name = id.text;
        out_bindings.push_back(id.text);
        return p;
    }

template <typename Target> void Parser::parse_variant_arm_pattern(Target& out) {
        out.span.start = peek().span.start;
        if (at("ok") || at("err")) {
            out.positional = true;
            out.variant = '.' + take().text;
            mark(need("("), SyntaxLayout::Tight);
            if (!at(")")) {
                out.fields.push_back("payload");
                if (sub_pattern_follows()) {
                    out.payload_patterns.push_back(parse_match_pattern(out.bindings));
                } else {
                    out.bindings.push_back(identifier().text);
                }
            }
            need(")");
        } else {
            mark(need("."), SyntaxLayout::Prefix);
            out.variant = '.' + identifier().text;
            if (eat("{")) {
                mark_previous(SyntaxLayout::List);
                bool has_sub = false;
                std::vector<std::shared_ptr<MatchPattern>> sub_pats;
                if (!at("}")) {
                    do {
                        const auto field = identifier();
                        out.fields.push_back(field.text);
                        if (eat(":")) {
                            if (sub_pattern_follows()) {
                                has_sub = true;
                                auto sub = parse_match_pattern(out.bindings);
                                sub_pats.push_back(std::move(sub));
                            } else {
                                auto b = identifier();
                                out.bindings.push_back(b.text);
                                auto leaf = std::make_shared<MatchPattern>();
                                if (b.text == "_") {
                                    leaf->kind = MatchPattern::Kind::Wildcard;
                                } else {
                                    leaf->kind = MatchPattern::Kind::Binding;
                                    leaf->name = b.text;
                                }
                                leaf->span = b.span;
                                sub_pats.push_back(std::move(leaf));
                            }
                        } else {
                            out.bindings.push_back(field.text);
                            auto leaf = std::make_shared<MatchPattern>();
                            leaf->kind = MatchPattern::Kind::Binding;
                            leaf->name = field.text;
                            leaf->span = field.span;
                            sub_pats.push_back(std::move(leaf));
                        }
                    } while (eat(",") && !at("}"));
                }
                need("}");
                if (has_sub) {
                    out.payload_patterns = std::move(sub_pats);
                }
            }
        }
        out.span.end = ts[pos - 1].span.end;
    }

std::vector<std::string> Parser::sorted_binding_names(const std::vector<std::string>& raw,
                                                         bool& has_duplicate) {
        std::vector<std::string> names;
        has_duplicate = false;
        for (const auto& b : raw) {
            if (b != "_") {
                names.push_back(b);
            }
        }
        std::sort(names.begin(), names.end());
        for (size_t i = 1; i < names.size(); ++i) {
            if (names[i] == names[i - 1]) {
                has_duplicate = true;
            }
        }
        return names;
    }

void Parser::match_pattern(MatchArm& arm) {
        if (eat("_")) {
            arm.wildcard = true;
            if (at("|")) {
                s.fail("E0003", "alternative `|` patterns cannot follow `_`", peek().span);
            }
        } else if (at("ok") || at("err") || at(".")) {
            parse_variant_arm_pattern(arm);
            if (at("|")) {
                bool dup0 = false;
                const auto base_names = sorted_binding_names(arm.bindings, dup0);
                if (dup0) {
                    s.fail("E0101", "duplicate binding name in `|` match pattern", arm.span);
                }
                while (eat("|")) {
                    if (!at("ok") && !at("err") && !at(".")) {
                        s.fail("E0003",
                               "alternative `|` patterns after a variant must name `.variant`, "
                               "`ok(...)`, or `err(...)`",
                               peek().span);
                    }
                    MatchArm::PatternAlternative alt;
                    parse_variant_arm_pattern(alt);
                    bool dup_alt = false;
                    const auto alt_names = sorted_binding_names(alt.bindings, dup_alt);
                    if (dup_alt) {
                        s.fail("E0101", "duplicate binding name in `|` match pattern", alt.span);
                    }
                    if (alt_names != base_names) {
                        s.fail("E0102", "alternative patterns in `|` must bind the same names",
                               alt.span);
                    }
                    arm.alternatives.push_back(std::move(alt));
                }
            }
        } else if (at("(") || at("{") || typed_struct_pattern_follows()) {
            arm.is_struct_pattern = true;
            arm.pattern = parse_match_pattern(arm.bindings);
            if (at("|")) {
                s.fail("E0003",
                       "alternative `|` patterns are not supported on tuple/struct patterns",
                       peek().span);
            }
        } else {
            // Integer / char literal, `a..=b` and half-open `a..b` (D-C220) range patterns,
            // `|`-separated (D650).
            arm.values = parse_value_patterns();
        }
    }

E Parser::pattern_literal() {
        auto start = peek().span.start;
        bool negative = eat("-");
        auto t = take();
        if (t.kind != Token::Number && t.kind != Token::Char) {
            s.fail("E0003", "expected a pattern: `_`, `.variant`, or an integer / char literal",
                   t.span);
        }
        if (negative && t.kind == Token::Char) {
            s.fail("E0003", "negative char literal: a char or byte pattern cannot be negated",
                   {start, t.span.end});
        }
        auto value = make_expr();
        value->kind = Expr::Integer;
        value->text = t.text;
        if (t.kind == Token::Char) {
            value->literal = t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
            size_t at = t.span.start;
            value->text = std::to_string(scan_char_literal(s, at));
        }
        value->span = t.span;
        if (!negative) {
            return value;
        }
        auto unary = make_expr();
        unary->kind = Expr::Unary;
        unary->text = "-";
        unary->span = {start, t.span.end};
        unary->args.push_back(std::move(value));
        return unary;
    }

std::string Parser::collapse_braces(std::string_view text, bool escapes) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            out += text[i];
            if (escapes && text[i] == '\\' && i + 1 < text.size()) {
                out += text[++i];
                if (text[i] == 'u' && i + 1 < text.size() && text[i + 1] == '{') {
                    for (++i; i < text.size() && text[i] != '}'; ++i) {
                        out += text[i];
                    }
                    if (i < text.size()) {
                        out += text[i];
                    }
                }
            } else if ((text[i] == '{' || text[i] == '}') && i + 1 < text.size() &&
                       text[i + 1] == text[i]) {
                ++i;
            }
        }
        return out;
    }

E Parser::interpolated(const Token& t) {
        std::vector<InterpolationHole> holes;
        if (!scans) {
            scans = std::make_shared<InterpolationScans>();
        }
        scan_interpolated(s, t.span.start, &holes, 0, scans.get());
        std::vector<std::string> segments;
        if (t.text.starts_with("$\"\"\"")) {
            // Each hole reads as one U+0001 byte, so decode_raw sees the line structure
            // (newlines inside a hole are not content lines), the marks map its error offsets
            // back to the source, and the value splits at the holes. Copying only this level's
            // own text keeps nested `$"""` linear (a full copy per level was O(size x depth)).
            std::string masked;
            std::vector<RawHoleMark> marks;
            size_t at = t.span.start + 1;
            for (const auto& hole : holes) {
                masked.append(s.text, at, hole.open - at);
                marks.push_back({masked.size(), hole.close + 1 - hole.open});
                masked += '\x01';
                at = hole.close + 1;
            }
            masked.append(s.text, at, t.span.end - at);
            if (static_cast<size_t>(std::count(masked.begin(), masked.end(), '\x01')) !=
                holes.size()) {
                s.fail("E0007", "an interpolated raw text literal cannot hold U+0001", t.span);
            }
            const auto value = decode_raw_masked(
                s, Token{masked, {t.span.start + 1, t.span.end}, Token::Text}, marks);
            size_t from = 0;
            for (size_t i = 0; i <= holes.size(); ++i) {
                const size_t to = i < holes.size() ? value.find('\x01', from) : value.size();
                segments.push_back(
                    collapse_braces(std::string_view(value).substr(from, to - from), false));
                from = to + 1;
            }
        } else {
            size_t at = t.span.start + 2;
            for (size_t i = 0; i <= holes.size(); ++i) {
                const size_t to = i < holes.size() ? holes[i].open : t.span.end - 1;
                const auto text =
                    collapse_braces(std::string_view(s.text).substr(at, to - at), true);
                // The segment's own span (quotes stand on `$"` / the braces): escape errors
                // point inside it, at the escape when no `{{` / `}}` collapsed.
                segments.push_back(
                    decode_text(s, Token{'"' + text + '"', {at - 1, to + 1}, Token::Text}));
                at = i < holes.size() ? holes[i].close + 1 : at;
            }
        }
        const auto text = [&](std::string value) {
            auto e = make_expr();
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Text;
            text_literals = true;
            e->text = std::move(value);
            e->span = t.span;
            return e;
        };
        const auto join = [&](E left, E right) {
            auto e = make_expr();
            e->kind = Expr::Binary;
            e->text = "+";
            e->interpolation = true;
            e->span = t.span;
            e->args.push_back(std::move(left));
            e->args.push_back(std::move(right));
            tree_limit(*e);
            return e;
        };
        E result = text(std::move(segments[0]));
        for (size_t i = 0; i < holes.size(); ++i) {
            const auto& hole = holes[i];
            const auto tokens = lex_range(s, hole.open + 1, hole.split, nullptr, scans.get());
            if (tokens.size() == 1) {
                s.fail("E0007", "an interpolation hole needs an expression",
                       {hole.open, hole.close + 1});
            }
            Parser inner(s, tokens, nullptr);
            inner.depth = depth;
            inner.scans = scans;
            auto value = inner.expr();
            if (inner.peek().kind != Token::End) {
                s.fail("E0003", "unexpected '" + inner.peek().text + "' in an interpolation hole",
                       inner.peek().span);
            }
            result = join(std::move(result), std::move(value));
            if (hole.split != hole.close) {
                // R5.9a: the raw `,alignment:format` text and its source range; a handler
                // target reads it (D614), any other use refuses it (D600).
                result->link_name = s.text.substr(hole.split, hole.close - hole.split);
                result->field_indices = {hole.split, hole.close};
            }
            if (!segments[i + 1].empty()) {
                result = join(std::move(result), text(std::move(segments[i + 1])));
            }
        }
        return result;
    }

E Parser::expr(int lowest, bool named_initializer, bool statement_match) {
        Guard guard(*this);
        E left;
        auto t = take();
        if (t.text == "fn") {
            left = closure_literal(t);
            if (lowest <= 13 && at("(")) {
                s.fail("E0003", "parenthesize a closure literal before calling it", peek().span);
            }
            return left;
        }
        if (t.text == "async" && (at("|") || at("||"))) {
            fail_note("E0003", "expected expression", peek().span,
                      "an async closure is `async fn(x: i32): i32 => ...` (no `|x|` syntax)");
        }
        if (t.text == "async" &&
            (at("fn") || (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn"))) {
            left = parse_async_closure(t);
            if (lowest <= 13 && at("(")) {
                s.fail("E0003", "parenthesize a closure literal before calling it", peek().span);
            }
            return left;
        }
        if (t.text == "@" && !at("build")) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   t.span);
        }
        if (t.text == "if") {
            left = if_expression(t); // D1107
        } else if (t.text == "match") {
            left = make_expr();
            left->kind = Expr::Match;
            left->args.push_back(expr(1, false));
            mark(need("{"), SyntaxLayout::Match);
            while (!at("}") && peek().kind != Token::End) {
                auto arm = make_match_arm();
                arm->span.start = peek().span.start;
                if (at_condition()) { // H5.4b gated arm
                    arm->target_conditions = gated_part("match arm");
                }
                match_pattern(*arm);
                // R8 carry: arm bindings are locals for closure capture lists (guard + body).
                const size_t outer_locals = local_names.size();
                local_names.insert(local_names.end(), arm->bindings.begin(), arm->bindings.end());
                if (eat("if")) { // L8 (D649) guard
                    arm->guard = expr(1, false);
                }
                need("=>");
                if (at("{")) {
                    arm->body = block();
                    eat(",");
                } else {
                    arm->expr = expr();
                    need(",");
                }
                local_names.resize(outer_locals);
                arm->span.end = ts[pos - 1].span.end;
                if (!arm->target_conditions.empty()) {
                    condition_blocks.push_back(
                        {{}, nullptr, left.get(), arm.get(), arm->span.start});
                }
                left->arms.push_back(std::move(arm));
            }
            need("}");
        } else if (t.text == "@") {
            left = embedding(t);
        } else if (t.text == "try") {
            left = make_expr();
            left->kind = Expr::Try;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "await") {
            // R9 step 3: `try await f()` = `try (await f())` (spec 20).
            left = make_expr();
            left->kind = Expr::Await;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == ".") {
            mark(t, SyntaxLayout::Prefix);
            left = make_expr();
            left->kind = Expr::Variant;
            left->text = '.' + identifier().text;
            if (named_initializer && eat("{")) {
                initializer(*left);
                left->kind = Expr::Variant;
            }
        } else if (t.text == "new") {
            left = make_expr();
            left->kind = Expr::New;
            if (at("fn")) {
                // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` boxes the closure's env;
                // the checker coerces the `own Env` to `own Fn(..)`.
                auto keyword = take();
                left->args.push_back(closure_literal(keyword));
                left->span = {t.span.start, left->args[0]->span.end};
                return left;
            }
            if (async_closure_follows()) {
                left->args.push_back(parse_async_closure(take()));
                left->span = {t.span.start, left->args[0]->span.end};
                return left;
            }
            auto value = make_expr();
            value->text = path(&value->module_segments);
            value->span.start = t.span.start;
            if (at("<")) {
                value->type_args = type_arguments();
            }
            need("{");
            initializer(*value);
            left->args.push_back(std::move(value));
        } else if (t.text == "&" && raw_address_follows()) {
            // `&raw place` / `&raw mut place` (D595: `raw` is contextual right after `&`).
            mark(t, SyntaxLayout::Prefix);
            take();
            left = make_expr();
            left->kind = Expr::RawAddress;
            left->text = eat("mut") ? "&raw mut" : "&raw";
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "&" || t.text == "*" || t.text == "move") {
            if (t.text != "move") {
                mark(t, SyntaxLayout::Prefix);
            }
            left = make_expr();
            left->kind = t.text == "&"   ? Expr::Borrow
                         : t.text == "*" ? Expr::Dereference
                                         : Expr::Move;
            left->text = t.text == "&" && eat("mut") ? "&mut" : t.text;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "-" || t.text == "-%" || t.text == "+" || t.text == "!" ||
                   t.text == "~") {
            mark(t, SyntaxLayout::Prefix);
            left = make_expr();
            left->kind = Expr::Unary;
            left->text = t.text;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "(") {
            if (at(")")) {
                s.fail("E0003", "empty tuple literal '()' does not exist", peek().span);
            }
            const auto check_named = [&] {
                if (peek().kind == Token::Word && pos + 1 < ts.size() && ts[pos + 1].text == ":") {
                    fail_note("E0003", "tuple elements cannot be named", ts[pos + 1].span,
                              "use a struct for named fields");
                }
            };
            check_named();
            auto first = expr();
            if (eat(",")) {
                if (at(")")) {
                    s.fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
                           peek().span);
                }
                mark(t, SyntaxLayout::List);
                left = make_expr();
                left->kind = Expr::Initializer;
                left->text = "$tuple";
                left->args.push_back(std::move(first));
                while (!at(")")) {
                    check_named();
                    left->args.push_back(expr());
                    if (!eat(",")) {
                        break;
                    }
                }
                need(")");
                left->field_names.reserve(left->args.size());
                for (size_t i = 0; i < left->args.size(); ++i) {
                    left->field_names.push_back(std::to_string(i));
                }
            } else {
                need(")");
                left = std::move(first);
                left->parenthesized = true;
            }
        } else if (t.text == "[") {
            mark(t, SyntaxLayout::List);
            left = make_expr();
            left->kind = Expr::ArrayLiteral;
            if (!at("]")) {
                left->args.push_back(expr());
                if (eat(";")) {
                    left->kind = Expr::ArrayRepeat;
                    AstArenaPauseGuard pause;
                    left->count = to_shared_expr(expr());
                } else {
                    while (eat(",") && !at("]")) {
                        left->args.push_back(expr());
                    }
                }
            }
            need("]");
        } else if (t.kind == Token::Text && t.text.front() == '$') {
            left = interpolated(t);
        } else {
            left = make_expr();
            left->text = t.text;
            if (t.text == "{") {
                left->text.clear();
                initializer(*left);
            } else if (t.kind == Token::Number) {
                left->kind = Expr::Integer;
            } else if (t.kind == Token::Char) {
                left->kind = Expr::Integer;
                left->literal = t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
                size_t at = t.span.start;
                left->text = std::to_string(scan_char_literal(s, at));
            } else if (t.kind == Token::Text && (t.text.front() == 'c' || t.text.front() == 'w')) {
                // R6a.9f: a C string literal (static CStr / WStr, NUL appended in lowering).
                left->kind = Expr::Integer;
                left->literal = t.text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
                c_text_literals = true;
                left->text = decode_c_text(s, t);
            } else if (t.kind == Token::Text && t.text.front() == 'b') {
                // R6a.9g: a byte string literal, a static `Slice<u8>` like `@build::embed`.
                left->kind = Expr::Integer;
                left->literal = Expr::Literal::Bytes;
                left->text = decode_byte_text(s, t);
            } else if (t.kind == Token::Text) {
                // A string literal: a static StringView over its decoded UTF-8 bytes (R2 step
                // 3). An Integer node like char literals, so borrow analysis sees a constant.
                left->kind = Expr::Integer;
                left->literal = Expr::Literal::Text;
                text_literals = true;
                left->text = decode_text(s, t);
            } else if (t.kind == Token::FloatNumber) {
                left->kind = Expr::Float;
            } else if (t.text == "true" || t.text == "false") {
                left->kind = Expr::Boolean;
            } else if (t.text == "null") {
                left->kind = Expr::Null;
            } else if (t.text == "try") {
                s.fail("E0901", "expression feature '" + t.text + "' is not implemented", t.span);
            } else if (t.kind == Token::Word) {
                validate_identifier(t);
                left->kind = Expr::Name;
                while (eat("::")) {
                    left->text += '.' + identifier().text;
                    ++left->module_segments;
                }
                if (type_arguments_follow()) {
                    left->type_args = type_arguments();
                }
            } else if (t.text == "|" || t.text == "||") {
                fail_note("E0003", "expected expression", t.span,
                          "a closure is `fn(x: i32): i32 => x + 1` (no `|x|` syntax)");
            } else {
                s.fail("E0003", "expected expression", t.span);
            }
        }
        left->span = {t.span.start, ts[pos - 1].span.end};
        tree_limit(*left);
        if (statement_match && left->kind == Expr::Match &&
            std::any_of(left->arms.begin(), left->arms.end(),
                        [](const auto& arm) { return static_cast<bool>(arm->body); })) {
            return left;
        }
        while (true) {
            if (at("::")) {
                s.fail("E0003", "'::' qualifies modules; use '.' for type/value members",
                       peek().span);
            }
            if (named_initializer && at("{") && left->kind == Expr::Name && lowest <= 13) {
                take();
                initializer(*left);
                continue;
            }
            if (at("(") && lowest <= 13) {
                if (left->kind == Expr::Variant) {
                    s.fail("E0102", "an enum variant is not callable", left->span);
                }
                if ((left->kind != Expr::Name && left->kind != Expr::Member) ||
                    left->parenthesized) {
                    // R4d d2: a call through a function pointer value (`(s.f)(x)`, `a[i](x)`):
                    // a Call with empty text, args[0] = the callee.
                    auto callee = std::move(left);
                    left = make_expr();
                    left->kind = Expr::Call;
                    left->span = callee->span;
                    left->args.push_back(std::move(callee));
                    mark(take(), SyntaxLayout::List);
                    if (!at(")")) {
                        do {
                            left->args.push_back(expr());
                        } while (eat(",") && !at(")"));
                    }
                    left->span.end = need(")").span.end;
                    tree_limit(*left);
                    continue;
                }
                mark(take(), SyntaxLayout::List);
                left->kind = left->kind == Expr::Member ? Expr::MethodCall : Expr::Call;
                if (left->kind == Expr::Call &&
                    (left->text == "size_of" || left->text == "align_of" ||
                     left->text == "offset_of")) {
                    layout_query_used = true;
                }
                if (!at(")")) {
                    do {
                        left->args.push_back(expr());
                    } while (eat(",") && !at(")"));
                }
                left->span.end = need(")").span.end;
                tree_limit(*left);
                continue;
            }
            if (at("as") && lowest <= 12) {
                take();
                auto cast = make_expr();
                cast->kind = Expr::Cast;
                cast->span.start = left->span.start;
                // D591: no pointer suffix after `as` (no cast makes a pointer), so
                // `x as u64 * 2` stays a multiplication.
                {
                    // Restored on a failed type too, so later `T*` still parse as pointers.
                    CastTypeScope scope(*this, true);
                    cast->cast_type = type();
                }
                cast->span.end = ts[pos - 1].span.end;
                cast->args.push_back(std::move(left));
                tree_limit(*cast);
                left = std::move(cast);
                continue;
            }
            if (at(".") && lowest <= 13 && pos + 1 < ts.size() &&
                (ts[pos + 1].kind == Token::Number || ts[pos + 1].kind == Token::FloatNumber)) {
                const auto pure_digits = [](std::string_view text) {
                    return !text.empty() && std::all_of(text.begin(), text.end(), digit);
                };
                take();
                auto tok = take();
                if (tok.kind == Token::Number) {
                    if (!pure_digits(tok.text)) {
                        s.fail("E0003", "tuple element index must be a decimal integer", tok.span);
                    }
                    auto member = make_expr();
                    member->kind = Expr::Member;
                    member->text = tok.text;
                    member->span = {left->span.start, tok.span.end};
                    member->args.push_back(std::move(left));
                    tree_limit(*member);
                    left = std::move(member);
                    continue;
                }
                const auto dot = tok.text.find('.');
                const auto first =
                    dot == std::string::npos ? std::string() : tok.text.substr(0, dot);
                const auto second =
                    dot == std::string::npos ? std::string() : tok.text.substr(dot + 1);
                const bool second_ident = valid_identifier(second) || second == "new";
                if (dot == std::string::npos || !pure_digits(first) ||
                    (!pure_digits(second) && !second_ident)) {
                    s.fail("E0003", "invalid member access after '.'", tok.span);
                }
                auto outer = make_expr();
                outer->kind = Expr::Member;
                outer->text = first;
                outer->span = {left->span.start, tok.span.start + dot};
                outer->args.push_back(std::move(left));
                tree_limit(*outer);
                auto inner = make_expr();
                inner->kind = Expr::Member;
                inner->text = second;
                if (second_ident && type_arguments_follow()) {
                    inner->type_args = type_arguments();
                }
                inner->span = {outer->span.start, ts[pos - 1].span.end};
                inner->args.push_back(std::move(outer));
                tree_limit(*inner);
                left = std::move(inner);
                continue;
            }
            if (at(".") && left->kind == Expr::Name) {
                take();
                left->type_args_on_type = left->type_args_on_type || left->type_args != nullptr;
                left->text += '.' + member_name().text;
                left->span.end = ts[pos - 1].span.end;
                // The checker expands a local-rooted dotted name into one Member node per
                // segment, and every later pass recurses through that chain: charge it as
                // expression depth here, before any tree is built.
                ++left->tree_depth;
                if (left->tree_depth > limits.expression) {
                    s.fail("E0002",
                           "expression tree depth exceeds the compiler's stack-derived limit of " +
                               std::to_string(limits.expression),
                           left->span);
                }
                // `S.m<T>(..)` / `value.m<T>(..)` (D468): a generic method's explicit args.
                // `Type<T>.m` keeps its args on the type.
                if (!left->type_args && type_arguments_follow()) {
                    left->type_args = type_arguments();
                    left->span.end = ts[pos - 1].span.end;
                }
                continue;
            }
            if (at(".") && lowest <= 13) {
                take();
                auto member = make_expr();
                member->kind = Expr::Member;
                member->text = member_name().text;
                // `p.f().cast<u8>()`: a generic method's explicit args after a call result
                // (H2.2a debt), same rule as the dotted-name path above.
                if (type_arguments_follow()) {
                    member->type_args = type_arguments();
                }
                member->span = {left->span.start, ts[pos - 1].span.end};
                member->args.push_back(std::move(left));
                tree_limit(*member);
                left = std::move(member);
                continue;
            }
            if (at("[") && lowest <= 13) {
                mark(take(), SyntaxLayout::Tight);
                auto index = make_expr();
                index->kind = Expr::Index;
                index->args.push_back(std::move(left));
                // L1 (D632): `xs[a..b]` / `[a..=b]` / `[..b]` / `[a..]` / `[..]` is a view of
                // the source (args = base, start [, end]; no end = to the length).
                if (at("..") || at("..=")) {
                    index->args.push_back(synthetic(Expr::Integer, "0", peek().span));
                } else {
                    index->args.push_back(expr());
                }
                if (at("..") || at("..=")) {
                    index->range_index = true;
                    const auto dots = take();
                    if (!at("]")) {
                        auto end = expr();
                        if (dots.text == "..=") {
                            auto bump = synthetic(Expr::Binary, "+", end->span);
                            bump->args.push_back(std::move(end));
                            bump->args.push_back(synthetic(Expr::Integer, "1", dots.span));
                            end = std::move(bump);
                        }
                        index->args.push_back(std::move(end));
                    } else if (dots.text == "..=") {
                        s.fail("E0003", "an inclusive range `..=` needs an end", dots.span);
                    }
                }
                index->span = {index->args[0]->span.start, need("]").span.end};
                tree_limit(*index);
                left = std::move(index);
                continue;
            }
            int p = precedence(peek().text);
            if (p < lowest || p == 0) {
                break;
            }
            auto op = take();
            auto right = expr(op.text == "??" ? p : p + 1, named_initializer);
            bool comparison = p == 7 || p == 8;
            if (comparison && !left->parenthesized && left->kind == Expr::Binary &&
                (precedence(left->text) == 7 || precedence(left->text) == 8)) {
                s.fail("E0004", "chained comparisons require explicit boolean operations", op.span);
            }
            auto binary = make_expr();
            binary->kind = Expr::Binary;
            binary->text = op.text;
            binary->span = {left->span.start, right->span.end};
            binary->args.push_back(std::move(left));
            binary->args.push_back(std::move(right));
            tree_limit(*binary);
            left = std::move(binary);
        }
        return left;
    }

bool Parser::async_closure_follows() const {
        if (!at("async")) {
            return false;
        }
        if (pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
            return true;
        }
        return pos + 2 < ts.size() && ts[pos + 1].text == "gen" && ts[pos + 2].text == "fn";
    }

[[noreturn]] void Parser::fail_async_generator(Span span, const char* message) {
        diagnostic_rules::fail(
            s, diagnostic_rules::async_generator, span, message, "async-generator",
            "Use `async fn` or implement `std::iter::Iterator` with `type Item = ...;`.",
            "async gen", {{"syntax", span, "async generator syntax"}});
    }

E Parser::parse_async_closure(const Token& async_tok) {
        if (eat("gen")) {
            Span err_span = async_tok.span;
            err_span.end = ts[pos - 1].span.end;
            fail_async_generator(err_span, "`async gen fn` closures have been removed");
        }
        const auto fn_kw = take();
        return closure_literal(fn_kw, /*async_closure=*/true, /*span_start=*/async_tok.span.start);
    }

E Parser::closure_literal(const Token& t, bool async_closure, size_t span_start) {
        // R4d d4 (D751): `fn [move a, move b](..)` moves (copies, when copyable) each named
        // enclosing binding into the closure's env; only `move` entries exist (spec 11).
        std::vector<std::string> moves;
        if (eat("[")) {
            while (!at("]")) {
                if (!eat("move")) {
                    s.fail("E0003",
                           "a closure capture list holds only 'move name' entries (other "
                           "captures borrow implicitly)",
                           peek().span);
                }
                const auto name = identifier();
                if (std::ranges::find(local_names, name.text) == local_names.end()) {
                    s.fail("E0100",
                           "closure capture '" + name.text +
                               "' names no enclosing parameter or local",
                           name.span);
                }
                if (std::ranges::find(moves, name.text) != moves.end()) {
                    s.fail("E0003", "closure captures '" + name.text + "' twice", name.span);
                }
                moves.push_back(name.text);
                if (!eat(",")) {
                    break;
                }
            }
            need("]");
        }
        if (!at("(") && !at("<")) {
            s.fail("E0003", "expected '(' after 'fn' in a closure literal", peek().span);
        }
        Function f;
        f.closure_moves = std::move(moves);
        f.name = "$closure" + std::to_string(closure_count++);
        f.span = t.span;
        if (span_start != SIZE_MAX) {
            f.span.start = span_start;
        }
        f.closure = true;
        f.async_function = async_closure;
        f.closure_outer = local_names;
        auto saved_types = type_parameter_names;
        const auto saved_locals = local_names;
        auto outer_generics = enclosing_generics;
        // The owner's declaration may follow the method. Name-only entries suffice
        // for this lexical decision. Declaration replaces the entire list with the
        // method's actual ordered binders, including inherited and added bounds.
        for (const auto& name : saved_types) {
            if (std::ranges::none_of(outer_generics,
                                     [&](const GenericParam& g) { return g.name == name; })) {
                GenericParam owner;
                owner.name = name;
                owner.span = t.span;
                outer_generics.push_back(std::move(owner));
            }
        }
        const size_t first_token = pos;
        signature(f);
        if (!f.generics.empty()) {
            s.fail("E0003", "a closure cannot declare type parameters; use a named fn", t.span);
        }
        if (!f.parameters.empty() && f.parameters.back().params) {
            s.fail("E0124", "a closure cannot take a `params` parameter; use a named fn",
                   f.parameters.back().span);
        }
        type_parameter_names = std::move(saved_types);
        enclosing_generics = outer_generics;
        for (const auto& p : f.parameters) {
            // A capture the parameter shadows would be silently dropped by the checker scan.
            if (std::ranges::find(f.closure_moves, p.name) != f.closure_moves.end()) {
                s.fail("E0100", "closure capture '" + p.name + "' is shadowed by a parameter",
                       p.span);
            }
            local_names.push_back(p.name);
        }
        if (at("=>")) {
            f.body = expression_body(f, true);
        } else if (at("{")) {
            f.body = block();
        } else {
            s.fail("E0003", "expected a closure body: '{ .. }' or '=> expression'", peek().span);
        }
        local_names = saved_locals;
        // d3 slice 7 (D755): a literal naming an enclosing type parameter (`fn(y: T): T`) is
        // generic over all of them; the checker makes a capturing one generic too.
        for (size_t i = first_token; i < pos && f.generics.empty(); ++i) {
            if (ts[i].kind == Token::Word &&
                std::ranges::any_of(outer_generics,
                                    [&](const GenericParam& g) { return g.name == ts[i].text; })) {
                f.generics = outer_generics;
            }
        }
        f.span.end = f.body->span.end;
        auto name = make_expr();
        name->kind = Expr::Name;
        name->text = f.name;
        name->span = f.span;
        closures.push_back(std::move(f));
        return name;
    }

S Parser::expression_body(Function& f, bool closure) {
        auto arrow = need("=>");
        if (at("{")) {
            s.fail("E0003", "an expression body cannot be a block; use a block body without '=>'",
                   peek().span);
        }
        auto statement = make_stmt();
        statement->span.start = peek().span.start;
        const bool plain_void = f.result.form == Type::Named && !f.result.args &&
                                (f.result.name == "void" || f.result.name == "never");
        statement->kind = plain_void ? Stmt::Expression : Stmt::Return;
        statement->expr = expr();
        // A closure's `=> e` ends with the expression (the enclosing statement owns the `;`).
        const auto end = closure ? statement->expr->span.end : need(";").span.end;
        statement->span.end = end;
        auto b = make_stmt();
        b->kind = Stmt::Block;
        b->span = {arrow.span.start, end};
        b->statements.push_back(std::move(statement));
        f.expression_body = true;
        return b;
    }

} // namespace crux::syntax_internal
