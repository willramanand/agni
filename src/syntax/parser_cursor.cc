#include "syntax/parser_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/module.h"
#include "model/type.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/literals.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

const std::vector<std::string>* Parser::owner_params(const std::string& owner) {
        if (!owner_generic_names) {
            owner_generic_names.emplace();
            for (size_t i = 0; i + 2 < ts.size(); ++i) {
                if ((ts[i].text != "struct" && ts[i].text != "enum") ||
                    ts[i + 1].kind != Token::Word || ts[i + 2].text != "<") {
                    continue;
                }
                auto& generic_names = (*owner_generic_names)[ts[i + 1].text];
                int angle_depth = 1;
                bool expect = true;
                for (size_t j = i + 3; j < ts.size() && angle_depth > 0; ++j) {
                    const auto& t = ts[j].text;
                    if (t == "{" || t == ";") {
                        break;
                    }
                    if (t == "<") {
                        ++angle_depth;
                    } else if (t == ">") {
                        --angle_depth;
                    } else if (t == ">>") {
                        angle_depth -= 2;
                    } else if (angle_depth == 1 && t == ",") {
                        expect = true;
                    } else if (angle_depth == 1 && expect && ts[j].kind == Token::Word &&
                               !((t == "linear" || t == "ref" || t == "const") &&
                                 j + 1 < ts.size() && ts[j + 1].kind == Token::Word)) {
                        generic_names.push_back(t);
                        expect = false;
                    }
                }
            }
        }
        const auto found = owner_generic_names->find(owner);
        return found == owner_generic_names->end() ? nullptr : &found->second;
    }

void Parser::drop_embeds(size_t origin) {
        const size_t from = origin < ts.size() ? ts[origin].span.start : SIZE_MAX;
        while (!embeds.empty() && embeds.back().start >= from) {
            embeds.pop_back();
        }
        // H5.4: the gated arms / blocks of the discarded nodes (select_target would touch freed
        // Stmt / Expr).
        std::erase_if(condition_blocks, [&](const auto& site) { return site.start >= from; });
    }

E Parser::embedding(const Token& at_sign) {
        mark(at_sign, SyntaxLayout::Prefix);
        identifier(); // `build` (expr() checked it)
        need("::");
        auto name = identifier();
        if (name.text != "embed" && name.text != "embed_text" && name.text != "embed_dir") {
            s.fail("E0801",
                   "unknown built-in '@build::" + name.text +
                       "' in an expression (only @build::embed / @build::embed_text / "
                       "@build::embed_dir)",
                   {at_sign.span.start, name.span.end});
        }
        const std::string spelled = "@build::" + name.text;
        mark(need("("), SyntaxLayout::Tight);
        if (peek().kind != Token::Text || peek().text.front() == '$') {
            s.fail("E0802", spelled + " takes one string literal path", peek().span);
        }
        auto path = take();
        if (at(",")) {
            s.fail("E0901", spelled + " does not support options such as `align = N`", peek().span);
        }
        need(")");
        auto e = make_expr();
        e->kind = Expr::Integer;
        if (name.text == "embed_dir") {
            e->literal = Expr::Literal::DirEntries;
            text_literals = true;
        } else if (name.text == "embed") {
            e->literal = Expr::Literal::Bytes;
        } else {
            e->literal = Expr::Literal::Text;
            text_literals = true;
        }
        e->text = decode_text(s, path);
        e->embed_pending = true;
        embeds.push_back({e.get(), at_sign.span.start});
        return e;
    }

Parser::BodyMark Parser::body_mark() const {
        return {pos,
                closures.size(),
                closure_count,
                hidden_loops,
                hidden_destructures,
                embeds.size(),
                condition_blocks.size(),
                resyncs,
                s.diagnostics.size(),
                s.warnings.size(),
                {range_value_used, inclusive_range_used, text_literals, c_text_literals,
                 layout_query_used}};
    }

void Parser::restore_body_mark(const BodyMark& mark) {
        pos = mark.pos;
        closures.resize(mark.closures);
        closure_count = mark.closure_count;
        hidden_loops = mark.hidden_loops;
        hidden_destructures = mark.hidden_destructures;
        embeds.resize(mark.embeds);
        condition_blocks.resize(mark.conditions);
        resyncs = mark.resyncs;
        s.diagnostics.resize(mark.diagnostics);
        s.warnings.resize(mark.warnings);
        range_value_used = mark.flags[0];
        inclusive_range_used = mark.flags[1];
        text_literals = mark.flags[2];
        c_text_literals = mark.flags[3];
        layout_query_used = mark.flags[4];
    }

bool Parser::body_unchanged(const BodyMark& mark) const {
        const BodyMark now = body_mark();
        if (now.closures != mark.closures || now.closure_count != mark.closure_count ||
            now.hidden_loops != mark.hidden_loops ||
            now.hidden_destructures != mark.hidden_destructures || now.embeds != mark.embeds ||
            now.conditions != mark.conditions || now.resyncs != mark.resyncs ||
            now.diagnostics != mark.diagnostics || now.warnings != mark.warnings ||
            !std::equal(std::begin(now.flags), std::end(now.flags), std::begin(mark.flags))) {
            return false;
        }
        // module(): the `StringView` / `CStr` / `WStr` imports scan every token; owner_params()
        // scans `struct` / `enum` heads.
        for (size_t k = mark.pos; k < now.pos && k < ts.size(); ++k) {
            const auto& t = ts[k];
            if (t.kind == Token::Word &&
                (t.text == "StringView" || t.text == "CStr" || t.text == "WStr" ||
                 t.text == "struct" || t.text == "enum")) {
                return false;
            }
        }
        return true;
    }

bool Parser::portable_signature(const Function& f) {
        return f.name.find('.') == std::string::npos && f.name != "main" &&
               f.destructor_target.empty() && !f.conformance_statement && !f.receiver &&
               !f.method_type && f.generics.empty() && f.owner_generics == 0 && !f.const_fn &&
               !f.async_function && !f.closure && !f.test && !f.bench &&
               f.c_abi == Function::CAbi::None && !f.builtin;
    }

bool Parser::decl_only_skippable(const Function& f) const {
        return decl_only_bodies && type_parameter_names.empty() && f.generics.empty() &&
               f.owner_generics == 0 && f.owner_bounds.empty() && !f.const_fn &&
               !f.async_function && !f.closure && !f.test && !f.bench &&
               f.c_abi == Function::CAbi::None && !f.builtin && f.destructor_target.empty() &&
               !f.conformance_statement && !f.method_type && f.name != "main";
    }

bool Parser::body_module_side_effects_clear(const BodyMark& mark) const {
        const BodyMark now = body_mark();
        return now.closures == mark.closures && now.closure_count == mark.closure_count &&
               now.embeds == mark.embeds && now.conditions == mark.conditions &&
               now.resyncs == mark.resyncs && now.diagnostics == mark.diagnostics &&
               now.warnings == mark.warnings &&
               std::equal(std::begin(now.flags), std::end(now.flags), std::begin(mark.flags));
    }

bool Parser::try_skip_decl_only_body(Function& f) {
        if (!at("{")) {
            return false;
        }
        const size_t saved_pos = pos;
        const bool saved_layout = layout_query_used;
        const bool saved_text = text_literals;
        const bool saved_ctext = c_text_literals;
        const auto restore = [&]() {
            pos = saved_pos;
            layout_query_used = saved_layout;
            text_literals = saved_text;
            c_text_literals = saved_ctext;
        };
        const Token lbrace = take();
        Token rbrace = lbrace;
        size_t brace_depth = 1;
        while (brace_depth > 0 && peek().kind != Token::End) {
            const Token t = take();
            if (t.kind == Token::Symbol) {
                if (t.text == "{") {
                    ++brace_depth;
                } else if (t.text == "}") {
                    --brace_depth;
                    if (brace_depth == 0) {
                        rbrace = t;
                    }
                } else if (t.text == ".." || t.text == "..=" ||
                           (t.text == "@" && peek().kind == Token::Word &&
                            (peek().text == "build" || peek().text == "target"))) {
                    // Range syntax may represent slice slicing, for-headers, or value Range;
                    // `@build`/`@target` also need full block parsing to preserve exact imports.
                    restore();
                    return false;
                }
            } else if (t.kind == Token::Word) {
                if (t.text == "fn" && peek().kind == Token::Symbol &&
                    (peek().text == "(" || peek().text == "[" || peek().text == "<")) {
                    // Closures lift $closureN functions into Module::functions.
                    restore();
                    return false;
                }
                if (t.text == "size_of" || t.text == "align_of" || t.text == "offset_of") {
                    layout_query_used = true;
                }
            } else if (t.kind == Token::Text) {
                if (!t.text.empty() && t.text.front() == '$') {
                    // Interpolated $"..." holes can contain arbitrary expressions/closures.
                    restore();
                    return false;
                }
                if (!t.text.empty() && (t.text.front() == 'c' || t.text.front() == 'w')) {
                    c_text_literals = true;
                } else if (t.text.empty() || t.text.front() != 'b') {
                    text_literals = true;
                }
            }
        }
        if (brace_depth != 0) {
            restore();
            return false;
        }
        auto empty = make_stmt();
        empty->kind = Stmt::Block;
        empty->span = {lbrace.span.start, rbrace.span.end};
        f.body = std::move(empty);
        f.lazy_body = f.body->span;
        f.body_portable = false;
        return true;
    }

bool Parser::raw_address_follows() const {
        if (type_remainder || !at("raw") || pos + 1 >= ts.size()) {
            return false;
        }
        static const std::set<std::string, std::less<>> operand_keywords = {
            "mut", "true", "false", "null", "move", "new", "match", "try", "await"};
        const auto& next = ts[pos + 1];
        return (next.kind == Token::Word &&
                (!reserved_word(next.text) || operand_keywords.contains(next.text))) ||
               next.kind == Token::Number || next.kind == Token::Char || next.kind == Token::Text ||
               next.text == "*" ||
               // H2.2c (D661): `&raw (*p).f` is a raw address; a call of a fn named `raw` is
               // borrowed as `&(raw(..))`.
               next.text == "(";
    }

bool Parser::visibility(std::optional<Span>* std_only, bool* package) {
        if (at("public") && pos + 1 < ts.size()) {
            const auto& nxt = ts[pos + 1].text;
            const bool field_decl = package && !std_only && ts[pos + 1].kind == Token::Word &&
                                    pos + 2 < ts.size() && ts[pos + 2].text == ":";
            if (field_decl || nxt == "fn" || nxt == "struct" || nxt == "enum" || nxt == "const" ||
                nxt == "type" || nxt == "static" || nxt == "interface" || nxt == "distinct" ||
                nxt == "inline" || nxt == "noinline" || nxt == "unsafe" || nxt == "async" ||
                nxt == "gen" || nxt == "c" || nxt == "reflect" || nxt == "ref" || nxt == "linear" ||
                nxt == "extern" || nxt == "export" || nxt == "@") {
                auto d =
                    diagnostic_rules::error(s, diagnostic_rules::visibility_public_keyword,
                                            peek().span, "use 'pub' to expose a declaration",
                                            "declare-visibility", "Replace `public` with `pub`.");
                d.fix = "pub";
                s.fail(std::move(d));
            }
        }
        const auto start = peek().span;
        if (!eat("pub")) {
            return false;
        }
        // D1106: `pub(pkg)` = public to the modules of the defining package (items, methods,
        // fields).
        if (at("(") && pos + 2 < ts.size() && ts[pos + 1].text == "pkg" &&
            ts[pos + 2].text == ")") {
            if (!package) {
                s.fail("E0003", "pub(pkg) applies to declarations and struct fields only", start);
            }
            mark(take(), SyntaxLayout::Tight);
            take();
            const auto end = take().span.end;
            if (package) {
                *package = true;
            }
            if (std_only) {
                *std_only = Span{start.start, end};
            }
            return true;
        }
        // L7.12: `pub(std)` has been consolidated into `pub(pkg)`.
        if (at("(") && pos + 2 < ts.size() && ts[pos + 1].text == "std" &&
            ts[pos + 2].text == ")") {
            const auto end = ts[pos + 2].span.end;
            auto d = diagnostic_rules::error(
                s, diagnostic_rules::visibility_pub_std, {start.start, end},
                "`pub(std)` has been consolidated into `pub(pkg)`", "declare-visibility",
                "Replace `pub(std)` with `pub(pkg)`.");
            d.fix = "pub(pkg)";
            s.fail(std::move(d));
        }
        return true;
    }

void Parser::recover_member(size_t open, size_t member_start) {
        drop_embeds(member_start);
        const auto& code = s.diagnostics.back().code;
        if (code != "E0003" && code != "E0004" && code != "E0106") {
            throw Stop{};
        }
        if (const size_t limit = error_limit(); limit != 0 && s.diagnostics.size() >= limit) {
            s.fail("E0002", error_limit_note(limit), peek().span);
        }
        int brace_depth = 0; // braces open inside the member at the error point
        for (size_t i = open + 1; i < pos; ++i) {
            brace_depth += ts[i].text == "{" ? 1 : ts[i].text == "}" ? -1 : 0;
        }
        while (peek().kind != Token::End) {
            if (brace_depth <= 0) {
                if (at("}")) {
                    return;
                }
                if (pos > member_start && (at("fn") || at("pub") || at("type"))) {
                    return;
                }
                if (eat(";")) {
                    return;
                }
            }
            if (eat("{")) {
                ++brace_depth;
            } else if (eat("}")) {
                if (--brace_depth <= 0) {
                    return;
                }
            } else {
                take();
            }
        }
    }

bool Parser::conformance_statement_start() const {
        if (!statement_word(pos)) {
            return false;
        }
        size_t i = path_end(pos);
        if (i < ts.size() && ts[i].text == "<") {
            const auto [close, rem] = angle_group(i);
            if (close < 0 || rem != 0) {
                return false; // aborted, or a `>>` run closed past the group (old: depth < 0)
            }
            i = static_cast<size_t>(close) + 1;
        }
        return i < ts.size() && ts[i].text == "impl";
    }

bool Parser::bounded_statement_head() const {
        if (!statement_word(pos)) {
            return false;
        }
        const size_t open = path_end(pos);
        if (open >= ts.size() || ts[open].text != "<") {
            return false;
        }
        const long long close = angle_group(open).close;
        if (close < 0) {
            return false;
        }
        for (auto i = open + 2; i < static_cast<size_t>(close); ++i) {
            if (ts[i].text == ":" && statement_word(i - 1)) {
                return true;
            }
        }
        return false;
    }

size_t Parser::path_end(size_t k) const {
        if (path_ends.empty()) {
            path_ends.assign(ts.size(), 0);
        }
        std::vector<size_t> chain;
        size_t j = k;
        while (path_ends[j] == 0 && j + 2 < ts.size() && ts[j + 1].text == "::" &&
               statement_word(j + 2)) {
            chain.push_back(j);
            ++statement_scanned;
            j += 2;
        }
        const size_t end = path_ends[j] != 0 ? path_ends[j] : j + 1;
        path_ends[j] = end;
        for (const size_t c : chain) {
            path_ends[c] = end;
        }
        return end;
    }

Parser::AngleClose Parser::angle_group(size_t q0) const {
        if (angle_closes.empty()) {
            angle_closes.assign(ts.size(), AngleClose{});
        }
        if (angle_closes[q0].close != -2) {
            return angle_closes[q0];
        }
        struct Frame {
            size_t q;
            long long depth; // angle frames
            char closer;     // bracket frames: ')' / ']'; 0 = angle frame
        };
        std::vector<Frame> frames{{q0, 1, 0}};
        const auto abort_all = [&] {
            for (const auto& f : frames) {
                angle_closes[f.q] = {-1, 0};
            }
            frames.clear();
        };
        // The top frame lost `levels` at token c: close every frame that reaches depth <= 0.
        const auto drop = [&](size_t c, long long levels) {
            while (!frames.empty()) {
                frames.back().depth -= levels;
                if (frames.back().depth > 0) {
                    return;
                }
                levels = -frames.back().depth;
                angle_closes[frames.back().q] = {static_cast<long long>(c), levels};
                frames.pop_back();
            }
        };
        size_t i = q0 + 1;
        while (!frames.empty()) {
            ++statement_scanned;
            if (i >= ts.size()) {
                abort_all();
                break;
            }
            const auto& x = ts[i].text;
            const char closer = frames.back().closer;
            if (ts[i].kind == Token::End || x == "{" || x == "}" || x == "=" ||
                (x == ";" && closer != ']')) {
                abort_all();
                break;
            }
            if (x == "(" || x == "[" || (closer == 0 && x == "<")) {
                if (const auto known = angle_closes[i]; known.close == -1) {
                    abort_all();
                    break;
                } else if (known.close >= 0) {
                    i = static_cast<size_t>(known.close);
                    if (x == "<") {
                        drop(i, known.rem);
                    }
                } else if (x == "<") {
                    frames.push_back({i, 1, 0});
                } else {
                    frames.push_back({i, 0, x == "(" ? ')' : ']'});
                }
            } else if (x == ")" || x == "]") {
                if (closer != x.front()) {
                    abort_all();
                    break;
                }
                angle_closes[frames.back().q] = {static_cast<long long>(i), 0};
                frames.pop_back();
            } else if (closer != 0) {
                // inside brackets: `<` / `>` are not angles
            } else if (!x.empty() && x.front() == '>' &&
                       x.find_first_not_of('>') == std::string::npos) {
                drop(i, static_cast<long long>(x.size()));
            }
            ++i;
        }
        return angle_closes[q0];
    }

void Parser::recover(size_t origin, bool declaration) {
        drop_embeds(origin);
        builtins.clear(); // H3.1a: a failed declaration's stack is not "unattached" (E0801)
        user_annotations.clear();
        const auto& code = s.diagnostics.back().code;
        if (code != "E0003" && code != "E0004" && code != "E0106") {
            throw Stop{};
        }
        if (const size_t limit = error_limit(); limit != 0 && s.diagnostics.size() >= limit) {
            s.fail("E0002", error_limit_note(limit), peek().span);
        }
        if (pos == origin && peek().kind != Token::End) {
            take();
        }
        int braces = 0;
        static const std::set<std::string> statement_starts = {
            "let",   "var",      "if",    "while", "for",    "return",
            "break", "continue", "match", "defer", "discard"};
        while (peek().kind != Token::End) {
            if (braces == 0) {
                if (declaration && (at("fn") || at("pub") || at("const") || at("type") ||
                                    at("struct") || at("enum") || at("drop") || at("interface") ||
                                    at("impl") || conformance_statement_start())) {
                    return;
                }
                if (!declaration && (at("}") || statement_starts.contains(peek().text))) {
                    return;
                }
                if (!declaration && eat(";")) {
                    return;
                }
            }
            if (eat("{")) {
                ++braces;
            } else if (eat("}")) {
                if (braces > 0) {
                    --braces;
                } else if (declaration) {
                    return;
                }
            } else {
                take();
            }
        }
    }

const char* Parser::foreign_token_note(const std::string& x) const {
        const auto& found = peek().text;
        if (found == "?") {
            return "Agni propagates an error with a prefix `try`: `let v = try f();` (no postfix "
                   "`?`)";
        }
        if (found == "!" && pos > 0 && ts[pos - 1].kind == Token::Word && pos + 1 < ts.size() &&
            ts[pos + 1].text == "(") {
            return "Agni has no macros (`name!(..)`); call a function";
        }
        if (x == "{" && found == "-" && pos + 1 < ts.size() && ts[pos + 1].text == ">") {
            return "Agni writes the result type after `:`: `fn f(x: i32): i32 { .. }`";
        }
        // SA.8 (D-C307): Zig's `errdefer f();` reads as the expression `errdefer` missing a `;`.
        if (x == ";" && pos > 0 && ts[pos - 1].text == "errdefer") {
            return "Agni has no `errdefer`: clean up through an owner's `drop`, a `defer` whose "
                   "call checks a success flag, or a `linear` guard the success path consumes";
        }
        return nullptr;
    }

void Parser::validate_identifier(const Token& token) {
        if (token.kind != Token::Word || reserved_word(token.text)) {
            if (token.text == "mut") {
                fail_note("E0003", "expected identifier", token.span,
                          "a binding that changes is `var x = ..`; `let` never reassigns (no "
                          "`let mut`)");
            }
            if (token.text == "new" && pos > 0 && &token == &ts[pos] && ts[pos - 1].text == "::") {
                fail_note("E0003", "expected identifier", token.span,
                          "type members use `.`: `Type.new()`; `::` only qualifies modules");
            }
            s.fail("E0003", "expected identifier", token.span);
        }
    }

S Parser::lazy_body(const Function& f) {
        local_names.clear();
        for (const auto& p : f.parameters) {
            local_names.push_back(p.name);
        }
        type_parameter_names.clear();
        // The file parse recorded this body as portable when it left each flag alone or found it
        // already set by an earlier fn; this parser starts with every flag false, so seed them.
        range_value_used = inclusive_range_used = text_literals = c_text_literals =
            layout_query_used = true;
        const auto mark = body_mark();
        auto body = block();
        const bool ok =
            f.body_portable ? body_unchanged(mark) : body_module_side_effects_clear(mark);
        if (peek().kind != Token::End || !ok) {
            return nullptr;
        }
        return body;
    }

} // namespace crux::syntax_internal
