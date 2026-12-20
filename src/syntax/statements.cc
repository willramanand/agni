#include "syntax/parser_internal.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/parser.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

bool Parser::for_in_pattern_follows() const {
        if (pos >= ts.size()) {
            return false;
        }
        if (ts[pos].kind == Token::Word && pos + 1 < ts.size() &&
            (ts[pos + 1].text == "in" || ts[pos + 1].text == ",")) {
            return true;
        }
        if (ts[pos].text != "(" && ts[pos].text != "{" && !typed_struct_pattern_follows()) {
            return false;
        }
        size_t i = pos;
        int paren = 0;
        int brace = 0;
        int angle = 0;
        bool saw_delim = false;
        while (i < ts.size()) {
            const auto& txt = ts[i].text;
            if (txt == ";" || ts[i].kind == Token::End) {
                return false;
            }
            if (txt == "(") {
                ++paren;
                saw_delim = true;
            } else if (txt == ")") {
                if (paren == 0) {
                    return false;
                }
                --paren;
            } else if (txt == "{") {
                ++brace;
                saw_delim = true;
            } else if (txt == "}") {
                if (brace == 0) {
                    return false;
                }
                --brace;
            } else if (txt == "<") {
                ++angle;
            } else if (txt == ">" && angle > 0) {
                --angle;
            }
            ++i;
            if (saw_delim && paren == 0 && brace == 0 && angle == 0) {
                return i < ts.size() && ts[i].text == "in";
            }
        }
        return false;
    }

S Parser::range_for(S loop) {
        BindingPattern pattern;
        if (at("(") || at("{") || typed_struct_pattern_follows()) {
            pattern = parse_binding_pattern(false);
        } else {
            const auto name = identifier();
            if (at(",")) {
                fail_note("E0003", "a `for` binds one pattern", peek().span,
                          "index and element: `for ((i, x) in xs.enumerate())`");
            }
            pattern.kind = BindingPattern::Kind::Name;
            pattern.name = name.text;
            pattern.span = name.span;
        }
        need("in");
        const auto tag = std::to_string(++hidden_loops);
        auto first = expr();
        const bool range = at("..") || at("..=");
        const bool inclusive = range && peek().text == "..=";
        E last;
        if (range) {
            take();
            last = expr();
        }
        const bool is_method_enum = !range && first->kind == Expr::MethodCall &&
                                    first->text == "enumerate" && first->args.size() == 1 &&
                                    !first->type_args;
        const bool is_call_enum = !range && first->kind == Expr::Call && first->args.empty() &&
                                  !first->type_args && first->text.ends_with(".enumerate") &&
                                  first->text.size() > std::string_view(".enumerate").size();
        const bool is_enumerate = is_method_enum || is_call_enum;
        if (is_method_enum) {
            first = std::move(first->args[0]);
            if (first->kind == Expr::Borrow) {
                first->parenthesized = false;
            }
        } else if (is_call_enum) {
            const size_t cut = first->text.size() - std::string_view(".enumerate").size();
            auto base = synthetic(Expr::Name, first->text.substr(0, cut), first->span);
            base->module_segments = first->module_segments;
            first = std::move(base);
        }
        const Span head{first->span.start, peek().span.start};
        need(")");
        const size_t saved_locals = local_names.size();
        collect_binding_names(pattern, local_names);
        auto user = block();
        local_names.resize(saved_locals);
        auto wrapper = make_stmt();
        wrapper->kind = Stmt::Block;
        wrapper->range_for = range;
        wrapper->for_enumerate = is_enumerate;
        wrapper->span = {loop->span.start, user->span.end};
        const auto index = "$i" + tag;
        E elem_init;
        if (range) {
            const auto end = "$end" + tag;
            const bool end_first = literal_bound(*first);
            auto start = hidden_binding(index, true, std::move(first), head);
            auto stop = hidden_binding(end, false, std::move(last), head);
            if (end_first) {
                wrapper->statements.push_back(std::move(stop));
                wrapper->statements.push_back(std::move(start));
            } else {
                wrapper->statements.push_back(std::move(start));
                wrapper->statements.push_back(std::move(stop));
            }
            auto compare = synthetic(Expr::Binary, inclusive ? "<=" : "<", head);
            compare->args.push_back(synthetic(Expr::Name, index, head));
            compare->args.push_back(synthetic(Expr::Name, end, head));
            loop->condition = std::move(compare);
            elem_init = synthetic(Expr::Name, index, pattern.span);
        } else {
            const auto view = "$s" + tag;
            // L1 slice 2 (D630): `for (x in &mut xs)` binds `x: &mut T` through an exclusive
            // view. The checker (`for_in_form`) turns the Block into the Iterator protocol
            // form when the iterable is not an array / view (D631, D-C265).
            wrapper->for_in = true;
            const bool exclusive =
                first->kind == Expr::Borrow && first->text == "&mut" && !first->parenthesized;
            if (exclusive) {
                first = std::move(first->args[0]);
            }
            wrapper->for_exclusive = exclusive;
            // A value that is not a place (`for (x in mk())`) is bound first: a view cannot
            // borrow a temporary. `&mut mk()` binds a `var`: the exclusive borrow needs a
            // mutable place.
            if (first->kind == Expr::Call || first->kind == Expr::MethodCall ||
                first->kind == Expr::ArrayLiteral || first->kind == Expr::ArrayRepeat ||
                first->kind == Expr::Try || first->kind == Expr::Match ||
                first->kind == Expr::Initializer) {
                const auto owner = "$a" + tag;
                wrapper->statements.push_back(
                    hidden_binding(owner, exclusive, std::move(first), head));
                first = synthetic(Expr::Name, owner, head);
            }
            auto all = synthetic(Expr::Index, "", head);
            all->range_index = true;
            all->args.push_back(std::move(first));
            all->args.push_back(synthetic(Expr::Integer, "0", head));
            // `&xs[..]`: a shared view, so the body may still read `xs` (a `SliceMut` / `&mut`
            // operand would otherwise keep its exclusive access).
            auto shared = synthetic(Expr::Borrow, exclusive ? "&mut" : "&", head);
            shared->args.push_back(std::move(all));
            wrapper->statements.push_back(hidden_binding(view, false, std::move(shared), head));
            auto start = hidden_binding(index, true, synthetic(Expr::Integer, "0", head), head);
            start->annotation = Type{"usize"};
            wrapper->statements.push_back(std::move(start));
            auto compare = synthetic(Expr::Binary, "<", head);
            compare->args.push_back(synthetic(Expr::Name, index, head));
            compare->args.push_back(synthetic(Expr::Call, view + ".len", head));
            loop->condition = std::move(compare);
            auto at_index = synthetic(Expr::Index, "", pattern.span);
            at_index->args.push_back(synthetic(Expr::Name, view, pattern.span));
            at_index->args.push_back(synthetic(Expr::Name, index, pattern.span));
            elem_init = synthetic(Expr::Borrow, exclusive ? "&mut" : "&", pattern.span);
            elem_init->args.push_back(std::move(at_index));
            if (is_enumerate) {
                auto pair = synthetic(Expr::Initializer, "$tuple", pattern.span);
                pair->field_names = {"0", "1"};
                pair->args.push_back(synthetic(Expr::Name, index, pattern.span));
                pair->args.push_back(std::move(elem_init));
                elem_init = std::move(pair);
            }
        }
        auto step = make_stmt();
        step->kind = Stmt::Assign;
        step->op = "+=";
        step->span = head;
        step->place = synthetic(Expr::Name, index, head);
        step->expr = synthetic(Expr::Integer, "1", head);
        loop->increment = std::move(step);
        if (inclusive) {
            // HX1.4 (L627): `a..=MAX` must not step past the end (`+= 1` overflowed: a debug
            // panic, an endless loop at release).
            const auto end = "$end" + tag;
            wrapper->statements.push_back(inclusive_range_step(
                *loop, [&](Span span) { return synthetic(Expr::Name, index, span); },
                [&](Span span) { return synthetic(Expr::Name, end, span); }, "$g" + tag, head));
        }
        auto body = make_stmt();
        body->kind = Stmt::Block;
        body->span = user->span;
        if (pattern.kind == BindingPattern::Kind::Name) {
            body->statements.push_back(
                hidden_binding(pattern.name, pattern.mut, std::move(elem_init), pattern.span));
        } else {
            const auto hidden = "$d" + std::to_string(++hidden_destructures);
            auto head_bind = hidden_binding(hidden, false, std::move(elem_init), pattern.span);
            head_bind->destructure = build_destructure_info(pattern, true);
            body->statements.push_back(std::move(head_bind));
            splice_pattern_elements(hidden, pattern, pattern.span, true, body->statements, false);
        }
        body->statements.push_back(std::move(user));
        loop->body = std::move(body);
        loop->span.end = wrapper->span.end;
        wrapper->statements.push_back(std::move(loop));
        return wrapper;
    }

bool Parser::let_name_form() {
        const auto& word = peek().text;
        return peek().kind == Token::Word && word != "_" && word != "ok" && word != "err" &&
               word != "true" && word != "false" && word != "null" && pos + 1 < ts.size() &&
               ts[pos + 1].text == "=";
    }

S Parser::while_let(S loop) {
        const auto let = take();
        loop->condition = synthetic(Expr::Boolean, "true", let.span);
        const auto stop = [&](Span span) {
            auto brk = make_stmt();
            brk->kind = Stmt::Break;
            brk->span = span;
            auto b = make_stmt();
            b->kind = Stmt::Block;
            b->span = span;
            b->statements.push_back(std::move(brk));
            return b;
        };
        auto inner = make_stmt();
        inner->span.start = let.span.start;
        if (let_name_form()) {
            inner->kind = Stmt::IfLet;
            inner->name = identifier().text;
            local_names.push_back(inner->name);
            need("=");
            inner->condition = expr(1, false);
            inner->body = block();
            inner->span.end = ts[pos - 1].span.end;
            inner->otherwise = stop({inner->span.end, inner->span.end});
        } else {
            inner = if_let_pattern(std::move(inner));
            auto& rest = *inner->expr->arms[1];
            if (rest.span.start != rest.span.end) {
                s.fail("E0003", "a `while let` has no `else`", rest.span);
            }
            rest.body = stop(rest.span);
        }
        if (at("else")) {
            s.fail("E0003", "a `while let` has no `else`", peek().span);
        }
        auto body = make_stmt();
        body->kind = Stmt::Block;
        body->span = inner->span;
        body->statements.push_back(std::move(inner));
        loop->body = std::move(body);
        loop->span.end = ts[pos - 1].span.end;
        return loop;
    }

S Parser::if_let_pattern(S st) {
        auto match = make_expr();
        match->kind = Expr::Match;
        match->span.start = st->span.start;
        auto arm = make_match_arm();
        arm->span.start = peek().span.start;
        match_pattern(*arm);
        need("=");
        match->args.push_back(expr(1, false));
        const size_t outer_locals = local_names.size();
        local_names.insert(local_names.end(), arm->bindings.begin(), arm->bindings.end());
        arm->body = block(); // R8 carry: pattern bindings are capturable locals
        local_names.resize(outer_locals);
        arm->span.end = ts[pos - 1].span.end;
        auto rest = make_match_arm();
        rest->wildcard = true;
        rest->span.start = ts[pos - 1].span.end;
        if (eat("else")) {
            rest->span.start = ts[pos - 1].span.start;
            rest->body = at("if") ? stmt() : block();
        } else {
            rest->body = make_stmt();
            rest->body->kind = Stmt::Block;
            rest->body->span = {rest->span.start, rest->span.start};
        }
        rest->span.end = ts[pos - 1].span.end;
        match->arms.push_back(std::move(arm));
        match->arms.push_back(std::move(rest));
        match->span.end = ts[pos - 1].span.end;
        st->kind = Stmt::Match;
        st->if_let_pattern = true;
        st->expr = std::move(match);
        st->span.end = ts[pos - 1].span.end;
        return st;
    }

void Parser::if_arm(MatchArm& arm) {
        Guard guard(*this);
        auto b = make_stmt();
        b->kind = Stmt::Block;
        auto opening = need("{");
        b->span.start = opening.span.start;
        // One line when the whole chain fits and every arm is just its value, else laid out
        // like a match body; no line break after its `}` (`if c { a } else { b } + 1`).
        mark(opening, SyntaxLayout::IfArm);
        const size_t outer_locals = local_names.size();
        const bool outer_tail = tail_allowed; // a nested `if` expression is the outer arm's tail
        bool tail = false;
        while (!at("}") && peek().kind != Token::End) {
            auto origin = pos;
            try {
                tail_allowed = true;
                tail_found = false;
                const bool nested_if = at("if") && pos + 1 < ts.size() && ts[pos + 1].text != "(" &&
                                       ts[pos + 1].text != "let";
                b->statements.push_back(nested_if ? simple() : stmt());
                tail_allowed = false;
                for (auto& part : spliced) {
                    b->statements.push_back(std::move(part));
                }
                spliced.clear();
                if (tail_found) {
                    tail = true;
                    break;
                }
            } catch (const Stop&) {
                tail_allowed = false;
                spliced.clear();
                recover(origin, false);
                ++resyncs;
            }
        }
        tail_allowed = outer_tail;
        tail_found = false;
        local_names.resize(std::min(local_names.size(), outer_locals));
        b->span.end = need("}").span.end;
        arm.span.end = b->span.end;
        if (tail) {
            arm.expr = std::move(b->statements.back()->expr);
            b->statements.pop_back();
        }
        if (!tail || !b->statements.empty()) {
            arm.body = std::move(b);
        }
    }

S Parser::block() {
        Guard guard(*this);
        auto b = make_stmt();
        b->kind = Stmt::Block;
        auto opening = need("{");
        b->span.start = opening.span.start;
        mark(opening, SyntaxLayout::Block);
        const size_t outer_locals = local_names.size();
        const bool outer_tail = std::exchange(tail_allowed, false); // D1107: nested block
        while (!at("}") && peek().kind != Token::End) {
            auto origin = pos;
            try {
                b->statements.push_back(stmt());
                for (auto& part : spliced) {
                    b->statements.push_back(std::move(part));
                }
                spliced.clear();
            } catch (const Stop&) {
                spliced.clear();
                recover(origin, false);
                ++resyncs;
            }
        }
        local_names.resize(std::min(local_names.size(), outer_locals)); // names end with the block
        tail_allowed = outer_tail;
        b->span.end = need("}").span.end;
        return b;
    }

E Parser::value_expr() {
        auto first = expr();
        if (!at("..") && !at("..=")) {
            return first;
        }
        const auto dots = take();
        const bool inclusive = dots.text == "..=";
        (inclusive ? inclusive_range_used : range_value_used) = true;
        auto last = expr();
        auto range = synthetic(Expr::Initializer, inclusive ? inclusive_range_alias : range_alias,
                               {first->span.start, last->span.end});
        range->field_names = {"start", "end"};
        range->args.push_back(std::move(first));
        range->args.push_back(std::move(last));
        tree_limit(*range);
        return range;
    }

bool Parser::destructure_follows() const {
        if (!(at("let") || at("var")) || pos + 1 >= ts.size()) {
            return false;
        }
        if (ts[pos + 1].text == "(" || ts[pos + 1].text == "{") {
            return true;
        }
        if (pos + 2 >= ts.size() || ts[pos + 1].kind != Token::Word) {
            return false;
        }
        const auto& next = ts[pos + 2].text;
        return next == "{" || next == "::" || next == "<";
    }

Parser::BindingPattern Parser::parse_binding_pattern(bool default_mut) {
        Guard guard(*this);
        BindingPattern result;
        if (at("(")) {
            result.kind = BindingPattern::Kind::Tuple;
            const auto opening = need("(");
            mark(opening, SyntaxLayout::List);
            if (at(")")) {
                s.fail("E0003", "a tuple pattern needs at least 2 elements",
                       Span{opening.span.start, peek().span.end});
            }
            while (!at(")")) {
                if (eat("..")) {
                    result.rest = true;
                    if (eat(",") && !at(")")) {
                        s.fail("E0003", "'..' must be the last element of a tuple pattern",
                               peek().span);
                    }
                    break;
                }
                const size_t idx = result.arity++;
                auto sub = parse_binding_element(default_mut);
                const Span el_span = sub.span;
                result.fields.push_back(
                    BindingPattern::Field{std::to_string(idx), el_span,
                                          std::make_unique<BindingPattern>(std::move(sub))});
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need(")");
            result.span = {opening.span.start, closing.span.end};
            if (result.arity == 0) {
                fail_note("E0003", "use `discard expr;` instead of an empty tuple pattern",
                          result.span, "write `discard expr;` to explicitly discard a value");
            }
            if (result.arity == 1 && !result.rest) {
                s.fail("E0003",
                       "a single-element tuple pattern is not valid (tuples have at least 2 "
                       "elements)",
                       result.span);
            }
            return result;
        }
        result.kind = BindingPattern::Kind::Struct;
        const Span start = peek().span;
        if (!at("{")) {
            result.struct_type = type();
        }
        const auto opening = need("{");
        mark(opening, SyntaxLayout::List);
        while (!at("}")) {
            if (eat("..")) {
                result.rest = true;
                if (eat(",") && !at("}")) {
                    s.fail("E0003", "'..' must be the last item in a struct pattern", peek().span);
                }
                break;
            }
            const bool saw_var = eat("var");
            const auto field = identifier();
            if (eat(":")) {
                if (saw_var) {
                    s.fail("E0003", "put `var` on the bound variable name after ':'", field.span);
                }
                auto sub = parse_binding_element(default_mut);
                result.fields.push_back(BindingPattern::Field{
                    field.text, field.span, std::make_unique<BindingPattern>(std::move(sub))});
            } else {
                auto leaf = std::make_unique<BindingPattern>();
                leaf->kind = BindingPattern::Kind::Name;
                leaf->span = field.span;
                leaf->name = field.text;
                leaf->mut = saw_var || default_mut;
                result.fields.push_back(
                    BindingPattern::Field{field.text, field.span, std::move(leaf)});
            }
            if (!eat(",")) {
                break;
            }
        }
        const auto closing = need("}");
        result.span = {start.start, closing.span.end};
        return result;
    }

Parser::BindingPattern Parser::parse_binding_element(bool default_mut) {
        if (at("(") || at("{") || typed_struct_pattern_follows()) {
            return parse_binding_pattern(default_mut);
        }
        BindingPattern el;
        if (eat("_")) {
            el.kind = BindingPattern::Kind::Wildcard;
            el.span = ts[pos - 1].span;
            return el;
        }
        if (at(".") || result_pattern_follows()) {
            s.fail("E0003",
                   "a variant pattern can fail to match: destructure it with `match` or `if let`, "
                   "not `let` / `for`",
                   peek().span);
        }
        const Span start = peek().span;
        const bool mut = eat("var") || default_mut;
        const auto id = identifier();
        if (id.text == "_") {
            el.kind = BindingPattern::Kind::Wildcard;
            el.span = id.span;
            if (mut && !default_mut) {
                s.fail("E0003", "wildcard '_' cannot be bound with 'var'", start);
            }
            return el;
        }
        el.kind = BindingPattern::Kind::Name;
        el.span = {start.start, id.span.end};
        el.name = id.text;
        el.mut = mut;
        return el;
    }

void Parser::collect_binding_names(const BindingPattern& bp, std::vector<std::string>& out) {
        if (bp.kind == BindingPattern::Kind::Name) {
            out.push_back(bp.name);
            return;
        }
        for (const auto& f : bp.fields) {
            if (f.sub) {
                collect_binding_names(*f.sub, out);
            }
        }
    }

std::shared_ptr<Stmt::Destructure> Parser::build_destructure_info(const BindingPattern& bp,
                                                              bool allow_ref) {
        auto d = std::make_shared<Stmt::Destructure>();
        d->tuple = bp.kind == BindingPattern::Kind::Tuple;
        d->arity = bp.arity;
        d->rest = bp.rest;
        d->allow_ref = allow_ref;
        if (bp.struct_type) {
            d->type = *bp.struct_type;
        }
        for (const auto& f : bp.fields) {
            const bool wild = !f.sub || f.sub->kind == BindingPattern::Kind::Wildcard;
            if (d->tuple && wild) {
                continue;
            }
            if (d->tuple) {
                d->indices.push_back(std::stoul(f.key));
            }
            d->fields.push_back(f.key);
            d->spans.push_back(f.span);
            if (wild) {
                d->names.emplace_back("_");
            } else if (f.sub->kind == BindingPattern::Kind::Name) {
                d->names.push_back(f.sub->name);
            } else {
                d->names.emplace_back("$nested");
            }
        }
        return d;
    }

void Parser::splice_pattern_elements(const std::string& hidden, const BindingPattern& bp, Span end_span,
                                 bool allow_ref, std::vector<S>& out, bool record_locals) {
        for (const auto& f : bp.fields) {
            if (!f.sub || f.sub->kind == BindingPattern::Kind::Wildcard) {
                continue;
            }
            auto member = synthetic(Expr::Member, f.key, f.span);
            member->args.push_back(synthetic(Expr::Name, hidden, f.span));
            auto moved = synthetic(Expr::Move, "move", f.span);
            moved->args.push_back(std::move(member));
            if (f.sub->kind == BindingPattern::Kind::Name) {
                auto binding =
                    hidden_binding(f.sub->name, f.sub->mut, std::move(moved), f.sub->span);
                binding->destructure_part = true;
                if (record_locals) {
                    local_names.push_back(f.sub->name);
                }
                out.push_back(std::move(binding));
            } else {
                const auto sub_hidden = "$d" + std::to_string(++hidden_destructures);
                auto sub = hidden_binding(sub_hidden, false, std::move(moved), f.span);
                sub->destructure_part = true;
                sub->destructure = build_destructure_info(*f.sub, allow_ref);
                out.push_back(std::move(sub));
                splice_pattern_elements(sub_hidden, *f.sub, f.span, allow_ref, out, record_locals);
            }
        }
        auto end = make_stmt();
        end->kind = Stmt::Discard;
        end->expr = synthetic(Expr::Name, hidden, end_span);
        end->span = end_span;
        end->destructure_part = true;
        end->destructure_end = true;
        out.push_back(std::move(end));
    }

S Parser::destructure(bool semicolon) {
        const auto keyword = take();
        const auto pattern = parse_binding_pattern(keyword.text == "var");
        std::optional<Type> annotation;
        if (eat(":")) {
            annotation = type();
        }
        need("=");
        auto value = value_expr();
        if (!semicolon) {
            s.fail("E0003", "a destructuring `let` is a statement of its own", keyword.span);
        }
        need(";");
        const Span span{keyword.span.start, ts[pos - 1].span.end};
        const auto hidden = "$d" + std::to_string(++hidden_destructures);
        auto head = hidden_binding(hidden, false, std::move(value), span);
        head->annotation = std::move(annotation);
        head->destructure = build_destructure_info(pattern, false);
        splice_pattern_elements(hidden, pattern, span, false, spliced, true);
        return head;
    }

S Parser::simple(bool semicolon) {
        if (destructure_follows()) {
            return destructure(semicolon);
        }
        auto st = make_stmt();
        st->span.start = peek().span.start;
        bool is_async_let = false;
        if (at("async") && pos + 1 < ts.size() &&
            (ts[pos + 1].text == "let" || ts[pos + 1].text == "var")) {
            const Span async_span = peek().span;
            take(); // `async`
            if (!semicolon) {
                s.fail("E0003", "`async let` is only allowed as a block statement", async_span);
            }
            if (at("var")) {
                s.fail("E0003", "`async let` bindings are immutable; use `async let`", peek().span);
            }
            is_async_let = true;
        }
        if (at("let") || at("var")) {
            st->kind = Stmt::Binding;
            st->async_let = is_async_let;
            st->mutable_binding = take().text == "var";
            if (at("_")) {
                fail_note("E0003", "'let _ = ...' is not valid; use 'discard ...;'", peek().span,
                          "to ignore a value, write `discard expr;`");
            }
            st->name = identifier().text;
            local_names.push_back(st->name);
            if (eat(":")) {
                st->annotation = type();
            }
            if (at(";")) {
                s.fail("E0901", "uninitialized locals are not supported; initialize this binding",
                       peek().span);
            }
            need("=");
            st->expr = value_expr();
        } else {
            st->expr = expr();
            st->kind = Stmt::Expression;
            static const std::set<std::string> assignment = {
                "=",  "+=", "-=",  "*=",  "/=",  "%=",  "&=",
                "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};
            if (assignment.contains(peek().text)) {
                st->kind = Stmt::Assign;
                st->op = take().text;
                if (st->expr->kind == Expr::Initializer && st->expr->text == "$tuple") {
                    fail_note("E0106", "destructuring assignment is not supported", st->expr->span,
                              "use `swap(&mut a, &mut b)` or separate assignments");
                }
                if (st->expr->kind != Expr::Name && st->expr->kind != Expr::Member &&
                    st->expr->kind != Expr::Dereference && st->expr->kind != Expr::Index) {
                    s.fail("E0106", "assignment requires an addressable place", st->expr->span);
                }
                st->place = std::move(st->expr);
                st->expr = value_expr();
            }
        }
        if (semicolon && tail_allowed && st->kind == Stmt::Expression && at("}")) {
            tail_found = true; // D1107: an `if` expression arm's value
        } else if (semicolon) {
            if (st->kind == Stmt::Expression && at("}")) {
                fail_note("E0003", "expected ';', found '}'", peek().span,
                          "a block never yields its last expression: end it with `;`, or write "
                          "`return value;` (Agni has no implicit tail return)");
            }
            need(";");
        }
        st->span.end = ts[pos - 1].span.end;
        return st;
    }

bool Parser::at_condition() const {
        if (!at("@") || pos + 2 >= ts.size() || ts[pos + 2].text != "::") {
            return false;
        }
        const auto& space = ts[pos + 1].text;
        return space == "target" || (space == "build" && pos + 3 < ts.size() &&
                                     (ts[pos + 3].text == "feature" ||
                                      ts[pos + 3].text == "profile" || ts[pos + 3].text == "test"));
    }

std::vector<TargetPredicate> Parser::gated_part(const char* what) {
        const size_t start = peek().span.start;
        auto conditions = target_annotations();
        if (!builtins.empty() || !user_annotations.empty()) {
            builtins.clear();
            user_annotations.clear();
            s.fail("E0122", std::string("a ") + what + " takes conditions only",
                   Span{start, peek().span.start});
        }
        return conditions;
    }

S Parser::stmt() {
        Guard guard(*this);
        if (at("{")) {
            return block();
        }
        if (at_condition()) {
            // H5.4 (spec 16 rule 5): conditions on a block statement; no `else` (D-H5.9).
            const size_t start = peek().span.start;
            auto conditions = target_annotations();
            if (!builtins.empty() || !user_annotations.empty() || !at("{")) {
                s.fail("E0122",
                       "conditions inside a function attach to block statements only: "
                       "`@target::os(\"windows\") { .. }`",
                       at("{") ? Span{start, peek().span.start} : peek().span);
            }
            auto inner = block();
            inner->span.start = start;
            condition_blocks.push_back(
                {std::move(conditions), inner.get(), nullptr, nullptr, start});
            return inner;
        }
        if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "{") {
            const auto start = take().span.start;
            auto inner = block();
            inner->unsafe_block = true;
            inner->span.start = start;
            return inner;
        }
        auto st = make_stmt();
        st->span.start = peek().span.start;
        // L5 (history.md#core-ergonomics section 5, D643): `name: while (...)` / `name: for (...)`.
        if (!type_remainder && peek().kind == Token::Word && !reserved_word(peek().text) &&
            pos + 1 < ts.size() && ts[pos + 1].text == ":") {
            const auto label = take();
            take();
            if (!at("while") && !at("for") &&
                !(at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "for")) {
                s.fail("E0913", "a label must precede a 'while' or 'for' loop", label.span);
            }
            st->label = label.text;
        }
        if (at("match")) {
            st->expr = expr(1, true, true);
            if (tail_allowed && at("}")) {
                st->kind = Stmt::Expression; // D1107: a match as an `if` expression arm's value
                tail_found = true;
            } else if (st->expr->kind == Expr::Match) {
                st->kind = Stmt::Match;
                eat(";");
            } else {
                st->kind = Stmt::Expression;
                need(";");
            }
        } else if (eat("if")) {
            st->kind = Stmt::If;
            if (eat("let")) {
                if (!let_name_form()) {
                    return if_let_pattern(std::move(st));
                }
                st->kind = Stmt::IfLet;
                st->name = identifier().text;
                local_names.push_back(st->name);
                need("=");
                st->condition = expr(1, false);
            } else {
                mark(need("("), SyntaxLayout::Control);
                st->condition = expr();
                need(")");
            }
            st->body = block();
            if (eat("else")) {
                st->otherwise = at("if") ? stmt() : block();
            }
        } else if (eat("while")) {
            st->kind = Stmt::While;
            if (at("let")) {
                return while_let(std::move(st));
            }
            mark(need("("), SyntaxLayout::Control);
            st->condition = expr();
            need(")");
            st->body = block();
        } else if (eat("for")) {
            st->kind = Stmt::For;
            mark(need("("), SyntaxLayout::Control);
            if (for_in_pattern_follows()) {
                return range_for(std::move(st));
            }
            if (!at(";")) {
                st->init = simple(false);
            }
            need(";");
            if (!at(";")) {
                st->condition = expr();
            }
            need(";");
            if (!at(")")) {
                st->increment = simple(false);
            }
            need(")");
            st->body = block();
        } else if (at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "for") {
            take(); // const
            take(); // for
            st->kind = Stmt::ConstFor;
            auto info = std::make_shared<Stmt::ConstForInfo>();
            if (at("<")) {
                info->bounds = generic_params();
                for (const auto& p : info->bounds) {
                    if (p.const_type) {
                        s.fail("E0003", "`const` parameters are not allowed on `const for`",
                               p.span);
                    }
                    if (p.default_type) {
                        s.fail("E0003", "type defaults are not allowed on `const for`", p.span);
                    }
                }
            }
            mark(need("("), SyntaxLayout::Control);
            const auto var = identifier();
            info->var_name = var.text;
            info->var_span = var.span;
            if (!eat("in")) {
                s.fail("E0003", "expected 'in' in `const for` header", peek().span);
            }
            st->expr = expr();
            need(")");
            st->const_for = std::move(info);
            const auto saved_types = type_parameter_names;
            const auto saved_locals = local_names;
            struct RestoreConstFor {
                std::vector<std::string>& types;
                std::vector<std::string> saved_t;
                std::vector<std::string>& locals;
                std::vector<std::string> saved_l;
                ~RestoreConstFor() {
                    types = std::move(saved_t);
                    locals = std::move(saved_l);
                }
            } restore{type_parameter_names, saved_types, local_names, saved_locals};
            for (const auto& p : st->const_for->bounds) {
                type_parameter_names.push_back(p.name);
            }
            local_names.push_back(st->const_for->var_name);
            st->body = block();
        } else if (eat("discard")) {
            st->kind = Stmt::Discard;
            st->expr = expr();
            need(";");
        } else if (at("consume") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Word &&
                   (ts[pos + 1].text == "self" ||
                    (pos + 2 < ts.size() && ts[pos + 2].text == ";"))) {
            take();
            const Token target = identifier();
            if (target.text != "self") {
                s.fail("E0003", "'consume' only ends 'self': write 'consume self;'", target.span);
            }
            auto name = make_expr();
            name->kind = Expr::Name;
            name->text = target.text;
            name->span = target.span;
            st->kind = Stmt::Discard;
            st->destructure_end = true;
            st->consume_self = true;
            st->expr = std::move(name);
            need(";");
        } else if (eat("defer")) {
            st->kind = Stmt::Defer;
            st->body = stmt();
        } else if (at("yield")) {
            const auto mark = body_mark();
            std::vector<std::pair<size_t, SyntaxLayout::Role>> saved_roles;
            size_t saved_type_paths = 0;
            if (layout) {
                saved_roles = layout->roles;
                saved_type_paths = layout->type_paths.size();
            }
            const auto saved_locals = local_names.size();
            try {
                return simple();
            } catch (const Stop&) {
                const bool post_yield_syntax_error =
                    mark.pos + 1 < ts.size() &&
                    (ts[mark.pos + 1].text == ";" || ts[mark.pos + 1].text == "." ||
                     ts[mark.pos + 1].text == "::" || ts[mark.pos + 1].text == "(" ||
                     ts[mark.pos + 1].text == "=" ||
                     (ts[mark.pos + 1].text.size() >= 2 && ts[mark.pos + 1].text.back() == '=' &&
                      ts[mark.pos + 1].text != "=="));
                const bool reached_assign = [&] {
                    for (size_t k = mark.pos + 1; k < pos && k < ts.size(); ++k) {
                        const auto& t = ts[k].text;
                        if (t == "=" || t == "+=" || t == "-=" || t == "*=" || t == "/=" ||
                            t == "%=" || t == "&=" || t == "|=" || t == "^=" || t == "<<=" ||
                            t == ">>=" || t == "+%=" || t == "-%=" || t == "*%=") {
                            return true;
                        }
                    }
                    return false;
                }();
                if (mark.pos + 1 >= ts.size() || post_yield_syntax_error || reached_assign) {
                    throw;
                }
                const Span word_span = ts[mark.pos].span;
                restore_body_mark(mark);
                if (layout) {
                    layout->roles = std::move(saved_roles);
                    layout->type_paths.resize(saved_type_paths);
                }
                local_names.resize(saved_locals);
                fail_note("E0901", "`yield` has been removed with `gen fn`", word_span,
                          "implement `std::iter::Iterator` with `type Item = ...;` instead");
            }
        } else if (eat("return")) {
            st->kind = Stmt::Return;
            if (!at(";")) {
                st->expr = value_expr();
            }
            need(";");
        } else if (at("break") || at("continue")) {
            st->kind = take().text == "break" ? Stmt::Break : Stmt::Continue;
            if (!at(";")) {
                st->label = identifier().text;
            }
            need(";");
        } else {
            static const std::set<std::string> later = {"unsafe", "match", "discard", "drop",
                                                        "const"};
            if (later.contains(peek().text)) {
                s.fail("E0901", "statement feature '" + peek().text + "' is not implemented",
                       peek().span);
            }
            return simple();
        }
        st->span.end = ts[pos - 1].span.end;
        return st;
    }

} // namespace crux::syntax_internal

namespace crux {
S inclusive_range_step(Stmt& loop, const std::function<E(Span)>& counter,
                       const std::function<E(Span)>& end, const std::string& flag, Span head) {
    const auto make = [&](Expr::Kind kind, std::string text) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = head;
        return e;
    };
    const auto block = [&](S inner) {
        auto st = make_stmt();
        st->kind = Stmt::Block;
        st->span = head;
        st->statements.push_back(std::move(inner));
        return st;
    };
    auto both = make(Expr::Binary, "&&");
    both->args.push_back(make(Expr::Name, flag));
    both->args.push_back(std::move(loop.condition));
    loop.condition = std::move(both);
    auto below = make(Expr::Binary, "<");
    below->args.push_back(counter(head));
    below->args.push_back(end(head));
    auto stop = make_stmt();
    stop->kind = Stmt::Assign;
    stop->op = "=";
    stop->span = head;
    stop->place = make(Expr::Name, flag);
    stop->expr = make(Expr::Boolean, "false");
    auto step = make_stmt();
    step->kind = Stmt::If;
    step->span = head;
    step->condition = std::move(below);
    step->body = block(std::move(loop.increment));
    step->otherwise = block(std::move(stop));
    loop.increment = std::move(step);
    auto binding = make_stmt();
    binding->kind = Stmt::Binding;
    binding->name = flag;
    binding->mutable_binding = true;
    binding->expr = make(Expr::Boolean, "true");
    binding->span = head;
    return binding;
}
} // namespace crux
