#include "syntax/parser_internal.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "annotations.hpp"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "source/span.h"
#include "syntax/layout.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/token.h"
#include "target.hpp"

namespace crux::syntax_internal {

std::optional<unsigned long long> Parser::literal_number(const std::string& text) {
        std::string digits;
        for (const char c : text) {
            if (c != '_') {
                digits += c;
            }
        }
        int base = 10;
        if (digits.size() > 2 && digits[0] == '0' &&
            std::isalpha(static_cast<unsigned char>(digits[1]))) {
            base = digits[1] == 'x' ? 16 : digits[1] == 'o' ? 8 : digits[1] == 'b' ? 2 : 0;
            digits.erase(0, 2);
        }
        if (base == 0 || digits.empty()) {
            return std::nullopt;
        }
        unsigned long long value = 0;
        for (const char c : digits) {
            const int digit = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                              : std::isxdigit(static_cast<unsigned char>(c))
                                  ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
                                  : base;
            if (digit >= base || value > (std::numeric_limits<unsigned long long>::max() -
                                          static_cast<unsigned>(digit)) /
                                             static_cast<unsigned>(base)) {
                return std::nullopt;
            }
            value = value * static_cast<unsigned>(base) + static_cast<unsigned>(digit);
        }
        return value;
    }

std::string Parser::directive_name(const BuiltinAnnotation& a) {
        if (a.space == "lint" && a.name == "deprecated") {
            return "@deprecated";
        }
        return "@" + a.space + "::" + a.name;
    }

void Parser::builtin_annotation(const Token& start, const Token& space, bool bare_deprecated) {
        BuiltinAnnotation a{bare_deprecated ? "lint" : space.text,
                            bare_deprecated ? "deprecated" : std::string{}, std::nullopt,
                            std::nullopt, start.span};
        Token name = space;
        if (!bare_deprecated) {
            need("::");
            name = identifier();
            a.name = name.text;
        }
        const auto* entry = annotations::find(a.space, a.name);
        if (!entry) {
            if (a.space == "layout" && a.name == "cb_element") {
                fail_note("E0801", "annotation '@layout::cb_element' was removed", name.span,
                          "use `@layout::gpu(...)` for GPU buffer layout checks instead");
            }
            if (import_aliases.contains(space.text)) {
                const std::string note_text = "'" + space.text +
                                              "' is a reserved annotation namespace; alias the "
                                              "import (e.g. `import ... as my_" +
                                              space.text + ";`) to use user annotations from it";
                fail_note("E0801", "unknown built-in annotation '" + directive_name(a) + "'",
                          name.span, note_text.c_str());
            }
            s.fail("E0801", "unknown built-in annotation '" + directive_name(a) + "'", name.span);
        }
        for (const auto& seen : builtins) {
            if (seen.space == a.space && seen.name == a.name) {
                s.fail("E0803", "repeated directive '" + directive_name(a) + "'",
                       {start.span.start, name.span.end});
            }
        }
        a.span.end = name.span.end;
        if (entry->argument == annotations::Argument::Deprecated) {
            if (at("(")) {
                mark(take(), SyntaxLayout::Tight);
                if (!at(")")) {
                    if (peek().kind == Token::Text) {
                        a.text = decode_text(s, take());
                        if (at(",")) {
                            s.fail("E0802",
                                   "@deprecated(\"...\") takes one reason string; for named "
                                   "fields write `@deprecated(since = \"...\", note = \"...\")`",
                                   peek().span);
                        }
                    } else {
                        bool seen_since = false;
                        bool seen_note = false;
                        std::string since_val;
                        std::string note_val;
                        do {
                            if (peek().kind != Token::Word) {
                                s.fail("E0802",
                                       "@deprecated takes a string literal or named fields "
                                       "`since = \"...\", note = \"...\"`",
                                       peek().span);
                            }
                            const auto key = take();
                            if (key.text != "since" && key.text != "note") {
                                s.fail("E0802",
                                       "unknown @deprecated field '" + key.text +
                                           "'; expected `since` or `note`",
                                       key.span);
                            }
                            if (!eat("=")) {
                                s.fail("E0802",
                                       "@deprecated field '" + key.text + "' requires `= \"...\"`",
                                       peek().span);
                            }
                            if (peek().kind != Token::Text) {
                                s.fail("E0802",
                                       "@deprecated '" + key.text +
                                           "' value must be a string "
                                           "literal",
                                       peek().span);
                            }
                            auto val = decode_text(s, take());
                            if (key.text == "since") {
                                if (seen_since) {
                                    s.fail("E0802", "duplicate 'since' argument in @deprecated",
                                           key.span);
                                }
                                seen_since = true;
                                since_val = std::move(val);
                            } else {
                                if (seen_note) {
                                    s.fail("E0802", "duplicate 'note' argument in @deprecated",
                                           key.span);
                                }
                                seen_note = true;
                                note_val = std::move(val);
                            }
                        } while (eat(",") && !at(")"));
                        if (seen_since || seen_note) {
                            a.text = seen_note ? std::move(note_val) : std::string{};
                            if (seen_since) {
                                a.more_texts.push_back(std::move(since_val));
                            }
                        }
                    }
                }
                a.span.end = need(")").span.end;
            }
            builtins.push_back(std::move(a));
            return;
        }
        bool parenthesized = false;
        if (at("(")) {
            parenthesized = true;
            mark(take(), SyntaxLayout::Tight);
            if (!at(")")) {
                auto argument = take();
                if (argument.kind == Token::Number) {
                    a.number = literal_number(argument.text);
                    if (!a.number) {
                        s.fail("E0802", directive_name(a) + " takes an unsuffixed integer literal",
                               argument.span);
                    }
                } else if (argument.kind == Token::Text) {
                    a.text = decode_text(s, argument);
                } else if (argument.kind == Token::Word) {
                    // H3.1b3 (D702): a const item name, `m::NAME` across modules; the checker
                    // folds it (and checks its range) before layouts.
                    std::string constant = argument.text;
                    Span constant_span = argument.span;
                    while (at("::")) {
                        take();
                        const auto part = identifier();
                        constant += "." + part.text;
                        constant_span.end = part.span.end;
                    }
                    a.constant = std::move(constant);
                    a.constant_span = constant_span;
                } else {
                    s.fail("E0802",
                           directive_name(a) + " takes an integer literal, a const name or a text",
                           argument.span);
                }
                // H7.4 / UA.1 / Test tags: FeatureList / TargetList / TagList take
                // comma-separated texts.
                while (entry &&
                       (entry->argument == annotations::Argument::FeatureList ||
                        entry->argument == annotations::Argument::TargetList ||
                        entry->argument == annotations::Argument::TagList) &&
                       a.text && at(",")) {
                    take();
                    const auto more = take();
                    if (more.kind != Token::Text) {
                        s.fail("E0802",
                               directive_name(a) +
                                   (entry->argument == annotations::Argument::TargetList
                                        ? " takes target names as texts"
                                    : entry->argument == annotations::Argument::TagList
                                        ? " takes tag names as texts"
                                        : " takes feature names as texts"),
                               more.span);
                    }
                    a.more_texts.push_back(decode_text(s, more));
                    if (a.more_texts.size() > 255) { // + the first > 256 (list bound)
                        s.fail("E0802",
                               directive_name(a) +
                                   (entry->argument == annotations::Argument::TargetList
                                        ? " takes at most 256 targets"
                                    : entry->argument == annotations::Argument::TagList
                                        ? " takes at most 256 tags"
                                        : " takes at most 256 features"),
                               more.span);
                    }
                }
                if (at(",")) {
                    s.fail("E0802", directive_name(a) + " takes at most one argument", peek().span);
                }
            }
            a.span.end = need(")").span.end;
        }
        auto bad = [&](const std::string& message) {
            s.fail("E0802", directive_name(a) + " " + message, a.span);
        };
        const bool numeric = entry->argument == annotations::Argument::PowerOfTwo ||
                             entry->argument == annotations::Argument::OptionalPowerOfTwo ||
                             entry->argument == annotations::Argument::BitWidth;
        if (a.constant) {
            if (!numeric) {
                bad("takes no const name");
            }
            builtins.push_back(std::move(a)); // range checked when the checker folds it
            return;
        }
        auto power_of_two = [&] {
            const auto n = a.number.value_or(0);
            if (!a.number || n == 0 || (n & (n - 1)) != 0 || n > annotations::max_alignment) {
                bad("takes a power of two from 1 to 2^32");
            }
        };
        switch (entry->argument) {
        case annotations::Argument::None:
            if (parenthesized) {
                bad("takes no argument");
            }
            break;
        case annotations::Argument::PowerOfTwo:
            power_of_two();
            break;
        case annotations::Argument::OptionalPowerOfTwo:
            if (parenthesized) {
                power_of_two();
            }
            break;
        case annotations::Argument::BitWidth:
            // H3.3a: 0 and widths past the field type are E0842 (checker check_bitfield).
            if (!a.number) {
                bad("takes a bit width from 1 to the field's width");
            }
            break;
        case annotations::Argument::Choice: {
            bool known = false;
            for (const auto choice : entry->choices) {
                known = known || (a.text && *a.text == choice);
            }
            if (!known) {
                std::string list;
                for (const auto choice : entry->choices) {
                    list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
                }
                bad("takes one of " + list);
            }
            break;
        }
        case annotations::Argument::TargetValue:
        case annotations::Argument::Deprecated:
            break; // handled before this switch
        case annotations::Argument::EmbedPath:
            s.fail("E0801",
                   directive_name(a) + " is an expression (`let data = " + directive_name(a) +
                       "(\"file\");`), not a declaration directive",
                   a.span);
            break;
        case annotations::Argument::FeatureList:
            // H7.4: names are checked against the target's table by the checker (E0802).
            if (!a.text) {
                bad("takes feature names as texts: `@codegen::target_feature(\"avx2\")`");
            }
            break;
        case annotations::Argument::Symbol:
            // R6a.8: the symbol's spelling is checked with the declaration (E0603 / E0611).
            if (!a.text) {
                bad("takes the C symbol as a text: `@link::name(\"symbol\")`");
            }
            break;
        case annotations::Argument::TargetList: {
            if (!a.text) {
                bad("takes target names as texts: `@meta::annotation(\"field\")`");
            }
            std::set<std::string> seen_targets;
            auto check_target = [&](const std::string& target_text) {
                bool known = false;
                for (const auto choice : entry->choices) {
                    if (target_text == choice) {
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    std::string list;
                    for (const auto choice : entry->choices) {
                        list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
                    }
                    bad("takes target names from " + list + ", not \"" + target_text + "\"");
                }
                if (!seen_targets.insert(target_text).second) {
                    bad("repeated target \"" + target_text + "\"");
                }
            };
            check_target(*a.text);
            for (const auto& more : a.more_texts) {
                check_target(more);
            }
            break;
        }
        case annotations::Argument::TagList: {
            if (!a.text) {
                bad("takes tag names as texts: `@test::tag(\"slow\")`");
            }
            std::set<std::string> seen_tags;
            auto check_tag = [&](const std::string& tag_text) {
                if (tag_text.empty() || tag_text.size() > 64) {
                    bad("takes tag names of 1-64 ASCII characters (`a-z`, `A-Z`, `0-9`, `_`, `.`, "
                        "`-`)");
                }
                for (char raw_ch : tag_text) {
                    const auto ch = static_cast<unsigned char>(raw_ch);
                    const bool ok_ch = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                       (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
                                       ch == '-';
                    if (!ok_ch) {
                        bad("invalid tag \"" + tag_text +
                            "\": use ASCII `a-z`, `A-Z`, `0-9`, `_`, `.`, `-`");
                    }
                }
                if (!seen_tags.insert(tag_text).second) {
                    bad("repeated tag \"" + tag_text + "\"");
                }
            };
            check_tag(*a.text);
            for (const auto& more : a.more_texts) {
                check_tag(more);
            }
            break;
        }
        }
        builtins.push_back(std::move(a));
    }

void Parser::user_annotation(const Token& start, const Token& first) {
        if (!at("::")) {
            s.fail("E0801",
                   "user annotations must be qualified (`@module::Name`), not '@" + first.text +
                       "'",
                   {start.span.start, first.span.end});
        }
        UserAnnotation ua;
        ua.path = first.text;
        ua.segment_spans.push_back(first.span);
        size_t segments = 1;
        while (at("::")) {
            take();
            auto seg = identifier();
            ua.path += '.' + seg.text;
            ua.segment_spans.push_back(seg.span);
            ++segments;
        }
        ua.path_span = {first.span.start, ua.segment_spans.back().end};
        if (at("(")) {
            s.fail("E0802",
                   "user annotation values use struct initializer syntax `@" + ua.path +
                       " { field: value }`, not positional `(...)`",
                   peek().span);
        }
        std::shared_ptr<Expr> init;
        {
            AstArenaPauseGuard pause;
            init = std::make_shared<Expr>();
            init->kind = Expr::Initializer;
            init->text = ua.path;
            init->module_segments = segments - 1;
            init->span = {start.span.start, ua.path_span.end};
            if (eat("{")) {
                initializer(*init);
                ua.span = {start.span.start, init->span.end};
            } else {
                init->rest_defaults = true;
                ua.span = {start.span.start, ua.path_span.end};
            }
        }
        ua.init = std::move(init);
        user_annotations.push_back(std::move(ua));
    }

void Parser::attach_builtins(std::vector<BuiltinAnnotation>& into, unsigned target) {
        for (const auto& a : builtins) {
            const auto* entry = annotations::find(a.space, a.name);
            if ((entry->targets & target) == 0) {
                s.fail("E0801", directive_name(a) + " attaches to " + std::string(entry->attaches),
                       a.span);
            }
        }
        // D695: a valid directive whose engine has not landed is refused, never ignored.
        for (const auto& a : builtins) {
            const auto* entry = annotations::find(a.space, a.name);
            if ((entry->effective & target) == 0) {
                s.fail("E0901", "'" + directive_name(a) + "' parsed but has no layout effect yet",
                       a.span);
            }
            if (a.space == "layout" && a.name == "gpu" && a.text && *a.text == "hlsl_cbuffer") {
                s.fail("E0901",
                       "'@layout::gpu(\"hlsl_cbuffer\")' parsed but has no layout effect yet",
                       a.span);
            }
        }
        into = std::move(builtins);
        builtins.clear();
    }

void Parser::refuse_unattached() {
        if (!builtins.empty()) {
            const auto& a = builtins.front();
            s.fail("E0801",
                   directive_name(a) + " does not attach to this declaration; it attaches to " +
                       std::string(annotations::find(a.space, a.name)->attaches),
                   a.span);
        }
        if (!user_annotations.empty()) {
            const auto& ua = user_annotations.front();
            s.fail("E0801",
                   "user annotation '@" + ua.path +
                       "' does not attach to this declaration; user annotations attach to struct, "
                       "enum, field, variant, or fn declarations",
                   ua.span);
        }
    }

bool Parser::user_annotation_attachable() const {
        size_t at_token = pos;
        if (at_token < ts.size() && ts[at_token].text == "pub") {
            ++at_token;
            if (at_token + 2 < ts.size() && ts[at_token].text == "(" &&
                (ts[at_token + 1].text == "pkg" || ts[at_token + 1].text == "std") &&
                ts[at_token + 2].text == ")") {
                at_token += 3;
            }
        }
        if (at_token >= ts.size()) {
            return false;
        }
        if ((ts[at_token].text == "extern" || ts[at_token].text == "export") &&
            at_token + 2 < ts.size() && parse_abi(ts[at_token + 1].text) &&
            (ts[at_token + 2].text == "fn" ||
             (ts[at_token + 2].text == "unsafe" && at_token + 3 < ts.size() &&
              ts[at_token + 3].text == "fn"))) {
            return true;
        }
        // `[reflect] [linear] [ref] [c] struct` or `[linear] [ref] enum`
        size_t s_tok = at_token;
        if (s_tok < ts.size() && ts[s_tok].text == "reflect") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "linear") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "ref") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "c" && s_tok + 1 < ts.size() &&
            ts[s_tok + 1].text == "struct") {
            ++s_tok;
        }
        if (s_tok < ts.size() && (ts[s_tok].text == "struct" || ts[s_tok].text == "enum")) {
            return true;
        }
        // `[const] [async|gen] [unsafe] fn`
        size_t f_tok = at_token;
        if (f_tok < ts.size() && ts[f_tok].text == "const") {
            ++f_tok;
        }
        if (f_tok < ts.size() && ts[f_tok].text == "async") {
            ++f_tok;
            if (f_tok < ts.size() && ts[f_tok].text == "gen") {
                ++f_tok;
            }
        } else if (f_tok < ts.size() && ts[f_tok].text == "gen") {
            ++f_tok;
        }
        if (f_tok < ts.size() && ts[f_tok].text == "unsafe") {
            ++f_tok;
        }
        return f_tok < ts.size() && ts[f_tok].text == "fn";
    }

bool Parser::directive_attachable() const {
        if (!builtins.empty() && std::ranges::all_of(builtins, [](const auto& a) {
                return a.space == "lint" && a.name == "deprecated";
            })) {
            if (user_annotation_attachable()) {
                return true;
            }
            size_t at_token = pos;
            if (at_token < ts.size() && ts[at_token].text == "pub") {
                ++at_token;
                if (at_token + 2 < ts.size() && ts[at_token].text == "(" &&
                    (ts[at_token + 1].text == "pkg" || ts[at_token + 1].text == "std") &&
                    ts[at_token + 2].text == ")") {
                    at_token += 3;
                }
            }
            if (at_token >= ts.size()) {
                return false;
            }
            if ((ts[at_token].text == "extern" || ts[at_token].text == "export") &&
                at_token + 2 < ts.size() && parse_abi(ts[at_token + 1].text) &&
                (ts[at_token + 2].text == "let" || ts[at_token + 2].text == "var" ||
                 ts[at_token + 2].text == "fn" || ts[at_token + 2].text == "unsafe")) {
                return true;
            }
            const auto& word = ts[at_token].text;
            const bool c_decl =
                word == "c" && at_token + 1 < ts.size() &&
                (ts[at_token + 1].text == "struct" || ts[at_token + 1].text == "union" ||
                 ts[at_token + 1].text == "enum" || ts[at_token + 1].text == "opaque");
            const bool unsafe_iface = word == "unsafe" && at_token + 1 < ts.size() &&
                                      ts[at_token + 1].text == "interface";
            return word == "const" || word == "type" || word == "distinct" || word == "interface" ||
                   word == "static" || word == "thread_local" || word == "let" || word == "var" ||
                   c_decl || unsafe_iface;
        }
        if (std::ranges::any_of(builtins, [](const auto& a) {
                return a.space == "task" || a.space == "codegen";
            })) {
            // Includes `pub(pkg) fn` / `async fn` / `const fn`. Function parsers validate details.
            return user_annotation_attachable();
        }
        size_t at_token = pos;
        if (at_token < ts.size() && ts[at_token].text == "pub") {
            ++at_token;
        }
        // L-7 slice 2: `@layout::..` on a `reflect struct` / `reflect c struct` (dylib tables).
        if (at_token + 1 < ts.size() && ts[at_token].text == "reflect" &&
            (ts[at_token + 1].text == "struct" || ts[at_token + 1].text == "c")) {
            ++at_token;
        }
        if (at_token >= ts.size()) {
            return false;
        }
        // R6a.7 slice 4: `extern C let / var` takes `@link::dllimport`; R6a.8: `extern` /
        // `export C fn` and `extern C let / var` take `@link::name`.
        if ((ts[at_token].text == "extern" || ts[at_token].text == "export") &&
            at_token + 2 < ts.size() && parse_abi(ts[at_token + 1].text) &&
            (ts[at_token + 2].text == "let" || ts[at_token + 2].text == "var" ||
             ts[at_token + 2].text == "fn" || ts[at_token + 2].text == "unsafe")) {
            return true;
        }
        const auto& word = ts[at_token].text;
        const bool c_record =
            word == "c" && at_token + 1 < ts.size() &&
            (ts[at_token + 1].text == "struct" || ts[at_token + 1].text == "union");
        // D780: `[pub] ref struct` takes `@runtime::lang_item`.
        const bool ref_record =
            word == "ref" && at_token + 1 < ts.size() && ts[at_token + 1].text == "struct";
        // LC5: `[pub] unsafe interface` (`Region`, `StableList`) takes `@runtime::lang_item`.
        const bool unsafe_iface =
            word == "unsafe" && at_token + 1 < ts.size() && ts[at_token + 1].text == "interface";
        // SA.6 slice 3: `[pub] [unsafe] fn` takes `@runtime::builtin`.
        const bool function = word == "fn" || (word == "unsafe" && at_token + 1 < ts.size() &&
                                               ts[at_token + 1].text == "fn");
        if (at_token == pos && ts[at_token].text == "test" && at_token + 1 < ts.size() &&
            ts[at_token + 1].kind == Token::Text && !ts[at_token + 1].text.empty() &&
            ts[at_token + 1].text.front() == '"') {
            return true;
        }
        // H4.3: `[pub] static NAME: T = init;` takes the Static directives.
        return word == "struct" || word == "enum" || word == "interface" || word == "let" ||
               word == "var" || word == "static" || word == "thread_local" || c_record ||
               ref_record || unsafe_iface || function;
    }

std::vector<BuiltinAnnotation>
    Parser::field_builtins(bool gpu_record, bool c_record, bool allow_user,
                   std::vector<UserAnnotation>* field_users) {
        auto conditions = target_annotations();
        if (!conditions.empty()) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   conditions.front().span);
        }
        std::vector<BuiltinAnnotation> result;
        attach_builtins(result, annotations::Field | (gpu_record ? annotations::GpuField : 0U) |
                                    (c_record ? annotations::CField : 0U));
        if (field_users && allow_user) {
            attach_user_annotations(*field_users);
        } else {
            refuse_unattached();
        }
        return result;
    }

std::vector<UserAnnotation> Parser::variant_field_annotations() {
        auto conditions = target_annotations();
        if (!conditions.empty()) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   conditions.front().span);
        }
        if (!builtins.empty()) {
            refuse_unattached();
        }
        std::vector<UserAnnotation> result;
        attach_user_annotations(result);
        return result;
    }

std::vector<TargetPredicate> Parser::target_annotations() {
        std::vector<TargetPredicate> result;
        while (at("@")) {
            if (is_at_import_c_at(pos)) {
                break;
            }
            take();
            auto start = ts[pos - 1];
            mark(start, SyntaxLayout::Prefix);
            auto space = identifier();
            if (space.text == "deprecated" && !at("::")) {
                builtin_annotation(start, space, true);
                continue;
            }
            // H5.3b: `@build::feature("x")` / `@build::profile("x")` / `@build::test` are
            // conditions; other `@build::` directives stay built-in annotations.
            const bool build_condition =
                space.text == "build" && at("::") && pos + 1 < ts.size() &&
                (ts[pos + 1].text == "feature" || ts[pos + 1].text == "profile" ||
                 ts[pos + 1].text == "test");
            if (space.text != "target" && !build_condition) {
                // Reserve only these spellings. A user module named task/lint may still define
                // annotations with other names.
                if (annotations::reserved_namespace(space.text) ||
                    ((space.text == "task" || space.text == "lint") && at("::") &&
                     pos + 1 < ts.size() && (pos + 2 >= ts.size() || ts[pos + 2].text != "::") &&
                     annotations::find(space.text, ts[pos + 1].text))) {
                    builtin_annotation(start, space);
                } else {
                    user_annotation(start, space);
                }
                continue;
            }
            need("::");
            if (build_condition) {
                auto name = take();
                result.push_back(condition_leaf(start, "build::" + name.text));
            } else {
                result.push_back(condition_term(start));
            }
        }
        return result;
    }

TargetPredicate Parser::condition_term(const Token& start) {
        Guard guard(*this);
        auto name = identifier();
        std::string predicate = name.text;
        if (predicate == "build" && at("::")) {
            need("::");
            predicate += "::" + identifier().text;
        }
        if (predicate != "any" && predicate != "all" && predicate != "not") {
            return condition_leaf(start, predicate, name.span);
        }
        TargetPredicate node;
        node.kind = predicate == "any"   ? TargetPredicate::Any
                    : predicate == "all" ? TargetPredicate::All
                                         : TargetPredicate::Not;
        node.predicate = predicate;
        mark(need("("), SyntaxLayout::Tight);
        if (!at(")")) {
            do {
                node.children.push_back(condition_term(peek()));
            } while (eat(","));
        }
        auto end = need(")");
        node.span = {start.span.start, end.span.end};
        if (node.children.empty() ||
            (node.kind == TargetPredicate::Not && node.children.size() != 1)) {
            s.fail("E0122",
                   node.kind == TargetPredicate::Not
                       ? "@target::not takes exactly one condition"
                       : "@target::" + predicate + " takes at least one condition",
                   node.span);
        }
        return node;
    }

TargetPredicate Parser::condition_leaf(const Token& start, const std::string& predicate,
                                   std::optional<Span> name_span) {
        if (!condition_predicate(predicate)) {
            s.fail("E0120", "unknown built-in target predicate '" + predicate + "'",
                   name_span.value_or(start.span));
        }
        if (predicate == "build::test") {
            if (at("(")) {
                s.fail("E0122", "@build::test does not take arguments", peek().span);
            }
            return {predicate, "", {start.span.start, ts[pos - 1].span.end}};
        }
        mark(need("("), SyntaxLayout::Tight);
        if (peek().kind != Token::Text) {
            s.fail("E0122", "target predicates require one compile-time string literal",
                   peek().span);
        }
        auto argument = take();
        auto value = decode_text(s, argument);
        auto end = need(")");
        if (!target_predicate_value(predicate, value)) {
            s.fail("E0121",
                   "invalid value '" + value + "' for " +
                       (predicate.starts_with("build::") ? "@" : "@target::") + predicate,
                   argument.span);
        }
        return {predicate, std::move(value), {start.span.start, end.span.end}};
    }

} // namespace crux::syntax_internal
