#include "syntax/parser_internal.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "annotations.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

bool Parser::valid_c_header_spec(std::string_view raw) {
        if (raw.empty()) {
            return false;
        }
        for (char raw_c : raw) {
            const auto c = static_cast<unsigned char>(raw_c);
            if (c < 0x20 || c > 0x7E) {
                return false;
            }
        }
        std::string_view inner = raw;
        if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
            inner = inner.substr(1, inner.size() - 2);
        }
        if (inner.empty() || inner.find('<') != std::string_view::npos ||
            inner.find('>') != std::string_view::npos ||
            inner.find('\\') != std::string_view::npos ||
            inner.find(':') != std::string_view::npos || inner.front() == '/' ||
            inner.back() == '/') {
            return false;
        }
        size_t pos_seg = 0;
        while (pos_seg < inner.size()) {
            const size_t next = inner.find('/', pos_seg);
            const std::string_view seg = next == std::string_view::npos
                                             ? inner.substr(pos_seg)
                                             : inner.substr(pos_seg, next - pos_seg);
            if (seg.empty() || seg == "." || seg == "..") {
                return false;
            }
            if (next == std::string_view::npos) {
                break;
            }
            pos_seg = next + 1;
        }
        return true;
    }

std::string Parser::parse_c_header_spec(Token& out_tok) {
        if (peek().kind != Token::Text || peek().text.empty() || peek().text.front() != '"' ||
            peek().text.starts_with("\"\"\"")) {
            s.fail("E0003", "expected single-line string literal C header path", peek().span);
        }
        out_tok = take();
        std::string header_spec = decode_text(s, out_tok);
        if (!valid_c_header_spec(header_spec)) {
            s.fail("E0003", "invalid C header path '" + header_spec + "'", out_tok.span);
        }
        return header_spec;
    }

std::string Parser::derive_c_import_alias(std::string_view raw_spec, Span span) {
        std::string_view inner = raw_spec;
        if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
            inner = inner.substr(1, inner.size() - 2);
        }
        if (const size_t slash = inner.find_last_of("/\\"); slash != std::string_view::npos) {
            inner.remove_prefix(slash + 1);
        }
        if (const size_t dot = inner.rfind('.'); dot != std::string_view::npos && dot > 0) {
            inner = inner.substr(0, dot);
        }
        std::string alias;
        alias.reserve(inner.size());
        for (char c : inner) {
            alias.push_back((alpha(c) || (!alias.empty() && digit(c))) ? c : '_');
        }
        if (!valid_identifier(alias)) {
            s.fail("E0003",
                   "cannot derive identifier alias from C header '" + std::string(raw_spec) + "'",
                   span);
        }
        return alias;
    }

void Parser::push_c_import(Module& m, std::string alias, std::string header_spec, Span span,
                       std::vector<TargetPredicate> conditions, bool public_import) {
        import_aliases.insert(alias);
        m.imports.push_back({"c." + alias, std::move(alias), span, std::move(conditions),
                             public_import, std::move(header_spec)});
    }

std::string Parser::path(size_t* qualifiers) {
        auto name = identifier().text;
        while (eat("::")) {
            name += '.' + identifier().text;
            if (qualifiers) {
                ++*qualifiers;
            }
        }
        return name;
    }

bool Parser::import_tree(const std::string& prefix, std::vector<ImportItem>& out) {
        Guard guard(*this);
        const auto start = peek().span.start;
        auto name = identifier().text;
        if (!prefix.empty()) {
            name = prefix + '.' + name;
        }
        while (eat("::")) {
            if (at("{")) {
                const auto open = take();
                mark(open, SyntaxLayout::List);
                if (at("}")) {
                    const auto close = take(); // resync then resumes at the `;`
                    s.fail("E0003", "an import group lists at least one name",
                           {open.span.start, close.span.end});
                }
                do {
                    import_tree(name, out);
                } while (eat(",") && !at("}"));
                need("}");
                return true;
            }
            if (at("*")) {
                s.fail("E0003", "glob imports are not supported; name each item: import a::{X, Y};",
                       peek().span);
            }
            name += '.' + identifier().text;
        }
        if (at(".")) {
            s.fail("E0003", "imports use '::'; migrate dotted module paths", peek().span);
        }
        const auto dot = name.find_last_of('.');
        auto alias = name.substr(dot == std::string::npos ? 0 : dot + 1);
        if (eat("as")) {
            alias = identifier().text;
        }
        out.push_back({std::move(name), std::move(alias), {start, ts[pos - 1].span.end}});
        return false;
    }

Module Parser::module() {
        Module m;
        // RF1.b (D1030): `@target::os("windows") module m;` gates the whole module.
        m.target_conditions = target_annotations();
        refuse_unattached();
        need("module");
        const auto root = peek().span;
        m.name = path();
        if (m.name == "std" || m.name.starts_with("std.")) {
            m.declared_std_root = root;
        }
        if (at(".")) {
            s.fail("E0003", "module paths use '::'; migrate dotted module declarations",
                   peek().span);
        }
        need(";");
        bool declarations_started = false;
        while (peek().kind != Token::End) {
            auto origin = pos;
            // A module declaration cannot capture parameters of an earlier function.
            local_names.clear();
            pending = {};
            partial.reset();
            try {
                refuse_unattached();
                // h3-1a nit: a stacked declaration starts at its first `@`, built-in or target.
                const auto declaration_start = peek().span.start;
                auto conditions = target_annotations();
                if ((!builtins.empty() && !directive_attachable()) ||
                    (!user_annotations.empty() && !user_annotation_attachable())) {
                    refuse_unattached(); // E0801 before the declaration parses (h3-1a nit)
                }
                pending.start = declaration_start;
                pending.conditions = conditions;
                const bool public_import =
                    at("pub") && pos + 1 < ts.size() &&
                    (ts[pos + 1].text == "import" || is_at_import_c_at(pos + 1) ||
                     is_const_import_c_at(pos + 1));
                if (public_import) {
                    eat("pub");
                }
                if (eat("import")) {
                    if (declarations_started) {
                        s.fail("E0003", "imports must precede other declarations",
                               {declaration_start, peek().span.start});
                    }
                    if (at("c") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Text) {
                        take(); // `c`
                        Token header_tok;
                        const std::string header_spec = parse_c_header_spec(header_tok);
                        std::string alias =
                            eat("as") ? identifier().text
                                      : derive_c_import_alias(header_spec, header_tok.span);
                        auto end = need(";").span.end;
                        push_c_import(m, std::move(alias), header_spec, {declaration_start, end},
                                      std::move(conditions), public_import);
                        continue;
                    }
                    std::vector<ImportItem> items;
                    const bool grouped = import_tree({}, items);
                    auto end = need(";").span.end;
                    for (auto& item : items) {
                        import_aliases.insert(item.alias);
                        // D1104: a grouped item spans its own text (diagnostics, the editor
                        // index); a flat import keeps the whole declaration.
                        m.imports.push_back({std::move(item.path), std::move(item.alias),
                                             grouped ? item.span : Span{declaration_start, end},
                                             conditions, public_import});
                    }
                    continue;
                }
                if (is_at_import_c_at(pos)) {
                    if (declarations_started) {
                        s.fail("E0003", "imports must precede other declarations",
                               {declaration_start, peek().span.start});
                    }
                    mark(take(), SyntaxLayout::Prefix); // `@`
                    identifier();                       // `import_c`
                    mark(need("("), SyntaxLayout::Tight);
                    Token header_tok;
                    const std::string header_spec = parse_c_header_spec(header_tok);
                    need(")");
                    std::string alias = eat("as")
                                            ? identifier().text
                                            : derive_c_import_alias(header_spec, header_tok.span);
                    auto end = need(";").span.end;
                    push_c_import(m, std::move(alias), header_spec, {declaration_start, end},
                                  std::move(conditions), public_import);
                    continue;
                }
                if (is_const_import_c_at(pos)) {
                    take(); // `const`
                    std::string alias = identifier().text;
                    need("=");
                    mark(take(), SyntaxLayout::Prefix); // `@`
                    identifier();                       // `import_c`
                    mark(need("("), SyntaxLayout::Tight);
                    Token header_tok;
                    std::string header_spec = parse_c_header_spec(header_tok);
                    need(")");
                    auto end = need(";").span.end;
                    push_c_import(m, std::move(alias), std::move(header_spec),
                                  {declaration_start, end}, std::move(conditions), public_import);
                    continue;
                }
                declarations_started = true;
                if (at("static_assert")) {
                    // H2.3a (spec section 13): parsed as the call the block statement form is.
                    auto assertion = expr();
                    const auto end = need(";").span.end;
                    if (assertion->kind != Expr::Call) {
                        s.fail("E0003", "expected static_assert(condition, \"message\");",
                               assertion->span);
                    }
                    m.static_asserts.push_back(
                        {std::move(assertion), {declaration_start, end}, std::move(conditions)});
                    continue;
                }
                if (at("test") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Text &&
                    ts[pos + 1].text.front() == '"') {
                    m.functions.push_back(
                        test_declaration(m, declaration_start, std::move(conditions)));
                    continue;
                }
                if (at("bench") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Text &&
                    ts[pos + 1].text.front() == '"') {
                    m.functions.push_back(
                        bench_declaration(m, declaration_start, std::move(conditions)));
                    continue;
                }
                Function f;
                f.span = peek().span;
                f.span.start = declaration_start;
                f.target_conditions = std::move(conditions);
                const auto modifiers_start = peek().span.start;
                StdOnlyNames std_only(m);
                f.public_symbol = visibility(&std_only.written, &std_only.package);
                f.package_only = std_only.package;
                pending.visible = f.public_symbol;
                auto inline_fn_follows = [&]() {
                    size_t t = pos + 1;
                    if (t < ts.size() && ts[t].text == "const") {
                        ++t;
                    }
                    if (t < ts.size() && ts[t].text == "async") {
                        ++t;
                        if (t < ts.size() && ts[t].text == "gen") {
                            ++t;
                        }
                    } else if (t < ts.size() && ts[t].text == "gen") {
                        ++t;
                    }
                    if (t < ts.size() && ts[t].text == "unsafe") {
                        ++t;
                    }
                    return t < ts.size() && ts[t].text == "fn";
                };
                if ((at("inline") || at("noinline")) && inline_fn_follows()) {
                    const auto kw = take();
                    std::string prefix =
                        modifiers_start < kw.span.start
                            ? s.text.substr(modifiers_start, kw.span.start - modifiers_start)
                            : std::string{};
                    while (!prefix.empty() && (prefix.back() == ' ' || prefix.back() == '\t' ||
                                               prefix.back() == '\r' || prefix.back() == '\n')) {
                        prefix.pop_back();
                    }
                    const Span fix_span =
                        prefix.empty() ? kw.span : Span{modifiers_start, kw.span.end};
                    auto d = diagnostic_rules::error(
                        s, diagnostic_rules::codegen_inline_keyword, fix_span,
                        "`" + kw.text + "` modifier has moved to `@codegen::" + kw.text + "`",
                        "declare-inline-hint",
                        "Move `" + kw.text + "` to `@codegen::" + kw.text +
                            "` before the function declaration.");
                    d.fix = "@codegen::" + kw.text + (prefix.empty() ? "" : " " + prefix);
                    s.fail(std::move(d));
                }
                // L-7 slice 3: `[pub] const fn f(..)` is a function evaluable at compile time.
                if (at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.const_fn = true;
                } else if (eat("const")) {
                    bool assoc_const = false;
                    auto name = identifier();
                    if (at(".")) {
                        // R4-11 (D1011): `const T.NAME: X = v;` = a conformance's associated
                        // constant, an ordinary constant named `T.NAME`.
                        take();
                        name.text += '.' + identifier().text;
                        assoc_const = true;
                    }
                    std::vector<BuiltinAnnotation> const_anns;
                    attach_builtins(const_anns, assoc_const ? 0U : annotations::Constant);
                    expect(Pending::Kind::Constant, name.text);
                    need(":");
                    auto ty = type();
                    need("=");
                    auto value = expr();
                    auto end = need(";");
                    m.constants.push_back({name.text,
                                           {},
                                           ty,
                                           std::move(value),
                                           {f.span.start, end.span.end},
                                           f.public_symbol});
                    m.constants.back().target_conditions = std::move(f.target_conditions);
                    continue;
                }
                if (eat("type")) {
                    auto name = identifier();
                    // R5c.1 slice 3 (as `fn Owner<T>.m`): the formatter keeps written owner args
                    // (E0419 in the checker), so their tokens go through the layout as type args;
                    // skip_owner_args alone moves past them unrecorded and `agni fmt` dropped them.
                    auto owner_args_at = [&]() {
                        const size_t owner_start = pos;
                        auto args = skip_owner_args();
                        if (args && layout) {
                            pos = owner_start;
                            type_arguments();
                        }
                        return args;
                    };
                    auto owner_args = owner_args_at();
                    if (at(".") || at("::")) {
                        refuse_unattached();
                        // IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;`,
                        // `type T.I<A>.Name = X;`, `type q::Sq.Name = X;`.
                        if (f.public_symbol) {
                            s.fail("E0003",
                                   "an associated type definition has no 'pub'; exposure "
                                   "follows the conformance",
                                   f.span);
                        }
                        AssociatedDefinition definition;
                        std::string owner = name.text;
                        std::string written = name.text;
                        while (!owner_args && eat("::")) {
                            const auto part = identifier().text;
                            owner += '.' + part;
                            written += "::" + part;
                        }
                        if (!owner_args) {
                            owner_args = owner_args_at();
                        }
                        definition.owner = Type{owner};
                        const size_t tail_start = pos;
                        auto tail = receiver_tail();
                        record_owner_args(m, owner_args, "type", written, tail_start);
                        definition.interface = std::move(tail.qualifier);
                        definition.name = tail.name.text;
                        need("=");
                        // RF2.d.6 (F-045): `type W.T = B.T;` forwards a generic owner's
                        // param's associated type (the owner's params, like a method's).
                        type_parameter_names.clear();
                        if (const auto* names = owner.find('.') == std::string::npos
                                                    ? owner_params(owner)
                                                    : nullptr) {
                            type_parameter_names = *names;
                        }
                        definition.type = type();
                        type_parameter_names.clear();
                        definition.span = {f.span.start, need(";").span.end};
                        definition.target_conditions = std::move(f.target_conditions);
                        m.associated_definitions.push_back(std::move(definition));
                        continue;
                    }
                    std::vector<BuiltinAnnotation> alias_anns;
                    attach_builtins(alias_anns, annotations::TypeAlias);
                    expect(Pending::Kind::Alias, name.text);
                    auto generics = generic_params();
                    need("=");
                    auto target = type();
                    auto end = need(";");
                    TypeAlias alias{
                        name.text, target, {f.span.start, end.span.end}, f.public_symbol};
                    alias.target_conditions = std::move(f.target_conditions);
                    alias.generics = std::move(generics);
                    m.aliases.push_back(std::move(alias));
                    continue;
                }
                // R4-13 (D948): `ref enum` / `linear enum` / `linear ref enum` (`ref` and
                // `linear` are plain words elsewhere).
                const bool linear_enum = at("linear") && pos + 1 < ts.size() &&
                                         (ts[pos + 1].text == "enum" ||
                                          (ts[pos + 1].text == "ref" && pos + 2 < ts.size() &&
                                           ts[pos + 2].text == "enum"));
                if (linear_enum) {
                    take();
                }
                const bool ref_enum =
                    at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "enum";
                if (ref_enum) {
                    take();
                }
                if (eat("enum")) {
                    Enumeration enumeration;
                    enumeration.ref_enum = ref_enum;
                    enumeration.linear = linear_enum;
                    enumeration.span.start = f.span.start;
                    const auto enumeration_name = identifier();
                    enumeration.name = enumeration_name.text;
                    expect(Pending::Kind::Enumeration, enumeration.name);
                    enumeration.module_name = m.name;
                    enumeration.public_symbol = f.public_symbol;
                    enumeration.target_conditions = std::move(f.target_conditions);
                    attach_builtins(enumeration.annotations, annotations::Enum);
                    attach_user_annotations(enumeration.user_annotations);
                    enumeration.generics = generic_params();
                    if (eat(":")) {
                        const size_t repr_start = peek().span.start;
                        enumeration.repr_type = type();
                        enumeration.repr_span = {repr_start, ts[pos - 1].span.end};
                    }
                    if (eat("impl")) {
                        conformance_list(m, Type{enumeration.name}, enumeration_name.span, false,
                                         enumeration.target_conditions, m.enumerations.size(),
                                         true);
                    }
                    mark(need("{"), SyntaxLayout::Enum);
                    while (!at("}") && peek().kind != Token::End) {
                        // H5.4b: `@build::feature("d3d12") d3d12 { .. },` gates one variant;
                        // UA.1: user annotations may attach to variants too.
                        std::vector<TargetPredicate> variant_conditions;
                        std::vector<BuiltinAnnotation> variant_builtins;
                        std::vector<UserAnnotation> variant_users;
                        const size_t variant_start = peek().span.start;
                        if (at("@")) {
                            variant_conditions = target_annotations();
                            attach_builtins(variant_builtins, annotations::Variant);
                            attach_user_annotations(variant_users);
                        }
                        auto name = identifier();
                        Variant variant{name.text, name.span, {}};
                        if (!variant_conditions.empty() || !variant_users.empty() ||
                            !variant_builtins.empty()) {
                            variant.span.start = variant_start;
                            variant.target_conditions = std::move(variant_conditions);
                            variant.user_annotations = std::move(variant_users);
                        }
                        if (at("wraps")) {
                            // R4b b3 (spec 8): contextual `name wraps E` = one field `cause: E`.
                            auto keyword = need("wraps");
                            auto cause = type();
                            variant.fields.push_back({"cause", cause, keyword.span, true});
                            variant.wraps = true;
                        } else if (eat("{")) {
                            mark_previous(SyntaxLayout::List);
                            if (!at("}")) {
                                do {
                                    auto field_users = variant_field_annotations();
                                    bool visible = visibility();
                                    auto field = identifier();
                                    need(":");
                                    auto field_type = type();
                                    variant.fields.push_back(
                                        {field.text, field_type, field.span, visible});
                                    variant.fields.back().user_annotations = std::move(field_users);
                                } while (eat(",") && !at("}"));
                            }
                            variant.span.end = need("}").span.end;
                        } else if (eat("=")) {
                            {
                                AstArenaPauseGuard pause;
                                variant.discriminant = to_shared_expr(expr());
                            }
                            variant.span.end = variant.discriminant->span.end;
                            if (at("wraps") || at("{")) {
                                s.fail("E0003",
                                       "a variant with a discriminant cannot have payload fields",
                                       peek().span);
                            }
                        }
                        enumeration.variants.push_back(std::move(variant));
                        if (!eat(",")) {
                            break;
                        }
                    }
                    enumeration.span.end = need("}").span.end;
                    m.enumerations.push_back(std::move(enumeration));
                    continue;
                }
                if (eat("distinct")) {
                    // H3.1c (spec section 5, section 20 `distinct`): `[pub] distinct D: T;` = a
                    // record of one hidden field `repr: T` the checker / lowering treat as T.
                    Structure structure;
                    structure.distinct = true;
                    structure.span.start = f.span.start;
                    const auto distinct_name = identifier();
                    structure.name = distinct_name.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, annotations::Distinct);
                    need(":");
                    const auto repr_start = peek().span.start;
                    auto repr = type();
                    const auto end = need(";");
                    structure.fields.push_back({"repr", repr, {repr_start, end.span.start}, false});
                    structure.span.end = end.span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // R6a.7 slice 3 (spec 14): `c enum E[: T] [impl I] { a = 1, .. }` = an open
                // distinct E: T (D-C240: T = c_int unless spelled); `c opaque N;` = an
                // incomplete C type (pointer use only).
                const bool c_enum = at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "enum";
                const bool c_opaque =
                    at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "opaque";
                if (c_enum || c_opaque) {
                    take();
                    take();
                    Structure structure;
                    structure.distinct = c_enum;
                    structure.c_enum = c_enum;
                    structure.c_opaque = c_opaque;
                    structure.span.start = f.span.start;
                    const auto declared = identifier();
                    structure.name = declared.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, annotations::Distinct);
                    if (c_opaque) {
                        structure.span.end = need(";").span.end;
                        m.structures.push_back(std::move(structure));
                        continue;
                    }
                    Span repr_span = declared.span;
                    Type repr{"c_int"};
                    if (eat(":")) {
                        const auto repr_start = peek().span.start;
                        repr = type();
                        repr_span = {repr_start, ts[pos - 1].span.end};
                    }
                    structure.fields.push_back({"repr", repr, repr_span, false});
                    if (eat("impl")) {
                        conformance_list(m, Type{structure.name}, declared.span, false,
                                         structure.target_conditions, m.structures.size());
                    }
                    mark(need("{"), SyntaxLayout::Enum);
                    while (!at("}") && peek().kind != Token::End) {
                        const auto member = identifier();
                        need("=");
                        std::string value;
                        if (at("-")) {
                            mark(take(), SyntaxLayout::Prefix);
                            value = "-";
                        }
                        const auto number = take();
                        if (number.kind != Token::Number) {
                            s.fail("E0003", "a c enum constant takes an integer literal",
                                   number.span);
                        }
                        value += number.text;
                        structure.c_enum_members.push_back(
                            {member.text, value, {member.span.start, number.span.end}});
                        if (!eat(",")) {
                            break;
                        }
                    }
                    structure.span.end = need("}").span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // L-7 slice 1 (spec 13): `reflect struct` / `reflect c struct`.
                const bool reflect_struct = at("reflect") && pos + 1 < ts.size() &&
                                            (ts[pos + 1].text == "struct" ||
                                             (ts[pos + 1].text == "c" && pos + 2 < ts.size() &&
                                              ts[pos + 2].text == "struct"));
                if (reflect_struct) {
                    take();
                }
                // H3.1b2 (D-C57): `c struct` = a struct with target C layout; H3.1b3: `c union`
                // = the same record with every member at offset 0.
                const bool c_struct =
                    at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "struct";
                const bool c_union = at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "union";
                // R4b b6 (D113): `ref struct` = a struct that may hold borrows (`ref` is a plain
                // word elsewhere).
                // DF.4a (spec 9 Linear): `linear struct` / `linear ref struct` (`linear` is a
                // plain word elsewhere).
                const bool linear_struct = at("linear") && pos + 1 < ts.size() &&
                                           (ts[pos + 1].text == "struct" ||
                                            (ts[pos + 1].text == "ref" && pos + 2 < ts.size() &&
                                             ts[pos + 2].text == "struct"));
                if (linear_struct) {
                    take();
                }
                const bool ref_struct =
                    at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "struct";
                if (c_struct || c_union || ref_struct) {
                    take();
                }
                if (c_union) {
                    take(); // `union` is a plain word outside `c union`
                }
                if (c_union || eat("struct")) {
                    Structure structure;
                    structure.c_layout = c_struct || c_union;
                    structure.c_union = c_union;
                    structure.reflect = reflect_struct;
                    structure.ref_struct = ref_struct;
                    structure.linear = linear_struct;
                    structure.span.start = f.span.start;
                    const auto structure_name = identifier();
                    structure.name = structure_name.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, c_union    ? annotations::CUnion
                                                           : c_struct ? annotations::CStruct
                                                                      : annotations::Struct);
                    if (c_union) {
                        refuse_unattached();
                    } else {
                        attach_user_annotations(structure.user_annotations);
                    }
                    structure.generics = generic_params();
                    if (reflect_struct && !structure.generics.empty()) {
                        s.fail("E0901", "reflect of a generic struct is not implemented",
                               structure_name.span);
                    }
                    if (at(":")) {
                        // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
                        // type name is only a c enum representation.
                        s.fail("E0003",
                               "legacy conformance list (`struct T: I`); write `struct T impl I`",
                               peek().span);
                    }
                    if (eat("impl")) {
                        conformance_list(m, Type{structure.name}, structure_name.span, false,
                                         structure.target_conditions, m.structures.size());
                    }
                    mark(need("{"), SyntaxLayout::Members);
                    // RF2.d.2 (F-030): field types may project the struct's params (`B.Device`).
                    type_parameter_names.clear();
                    for (const auto& g : structure.generics) {
                        type_parameter_names.push_back(g.name);
                    }
                    const bool gpu_record =
                        std::any_of(structure.annotations.begin(), structure.annotations.end(),
                                    [](const BuiltinAnnotation& a) {
                                        return a.space == "layout" && a.name == "gpu";
                                    });
                    while (!at("}") && peek().kind != Token::End) {
                        std::vector<UserAnnotation> field_users;
                        auto field_annotations = field_builtins(gpu_record, c_struct && !c_union,
                                                                !c_union, &field_users);
                        bool package = false;
                        bool visible = visibility(nullptr, &package);
                        auto name = identifier();
                        need(":");
                        auto field_type = type();
                        E default_value;
                        if (at("=")) { // RF1.a: `name: T = const_expr;` (spec section 9)
                            if (!structure.generics.empty()) {
                                s.fail("E0901",
                                       "field defaults on a generic struct are not supported yet",
                                       peek().span);
                            }
                            take();
                            default_value = expr();
                        }
                        auto end = need(";");
                        structure.fields.push_back(
                            {name.text, field_type, {name.span.start, end.span.end}, visible});
                        structure.fields.back().package_only = package;
                        structure.fields.back().annotations = std::move(field_annotations);
                        structure.fields.back().user_annotations = std::move(field_users);
                        if (default_value) {
                            structure.fields.back().has_default = true;
                            const Span at = default_value->span;
                            m.constants.push_back({default_constant_name(structure.name, name.text),
                                                   {},
                                                   field_type,
                                                   std::move(default_value),
                                                   at,
                                                   false});
                            m.constants.back().target_conditions = structure.target_conditions;
                        }
                    }
                    type_parameter_names.clear();
                    structure.span.end = need("}").span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
                const bool unsafe_interface =
                    at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "interface";
                if (unsafe_interface) {
                    take();
                }
                if (eat("interface")) {
                    Interface interface;
                    attach_builtins(interface.annotations, annotations::Interface);
                    interface.unsafe_interface = unsafe_interface;
                    interface.span.start = f.span.start;
                    interface.name = identifier().text;
                    interface.module_name = m.name;
                    interface.public_symbol = f.public_symbol;
                    interface.target_conditions = std::move(f.target_conditions);
                    interface.generics = generic_params();
                    const size_t open = pos;
                    mark(need("{"), SyntaxLayout::Members);
                    while (!at("}") && peek().kind != Token::End) {
                        const size_t member_start = pos;
                        try {
                            if (eat("type")) {
                                const size_t head = ts[pos - 1].span.start;
                                interface.types.push_back(associated_type(false));
                                interface.types.back().head = head;
                                continue;
                            }
                            // R4-11 (D1011): `const NAME: T;` (each conformance gives it).
                            if (eat("const")) {
                                AssociatedConst c;
                                c.head = ts[pos - 1].span.start;
                                auto name = identifier();
                                c.name = name.text;
                                c.span = name.span;
                                need(":");
                                c.type = type();
                                if (at("=")) {
                                    s.fail("E0901",
                                           "a default value for an interface constant is not "
                                           "supported; each conformance writes `const T." +
                                               c.name + ": .. = ..;`",
                                           peek().span);
                                }
                                c.span.end = need(";").span.end;
                                interface.constants.push_back(std::move(c));
                                continue;
                            }
                            // DF.3b (D124): `ref type X;` lets a conformance's X borrow.
                            if (at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "type") {
                                const size_t head = ts[pos].span.start;
                                take();
                                take();
                                interface.types.push_back(associated_type(false));
                                interface.types.back().ref = true;
                                interface.types.back().head = head;
                                continue;
                            }
                            Function requirement;
                            requirement.span = peek().span;
                            bool req_async = false;
                            if (at("async") && pos + 1 < ts.size() &&
                                (ts[pos + 1].text == "fn" || ts[pos + 1].text == "unsafe" ||
                                 (ts[pos + 1].text == "gen" && pos + 2 < ts.size() &&
                                  ts[pos + 2].text == "fn"))) {
                                const Span async_span = take().span;
                                if (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                                    Span gen_span = async_span;
                                    gen_span.end = take().span.end;
                                    fail_async_generator(gen_span,
                                                         "`async gen fn` has been removed");
                                }
                                req_async = true;
                            }
                            requirement.unsafe_function = eat("unsafe");
                            if (!req_async && at("async") && pos + 1 < ts.size() &&
                                (ts[pos + 1].text == "fn" ||
                                 (ts[pos + 1].text == "gen" && pos + 2 < ts.size() &&
                                  ts[pos + 2].text == "fn"))) {
                                const Span async_span = take().span;
                                if (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                                    Span gen_span = async_span;
                                    gen_span.end = take().span.end;
                                    fail_async_generator(gen_span,
                                                         "`async gen fn` has been removed");
                                }
                                req_async = true;
                            }
                            if (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                                const Span gen_span = take().span;
                                fail_note("E0901", "`gen fn` has been removed", gen_span,
                                          "implement `std::iter::Iterator` with `type Item = ...;` "
                                          "instead");
                            }
                            need("fn");
                            auto name = identifier();
                            requirement.name = name.text;
                            signature(requirement);
                            if (!requirement.parameters.empty() &&
                                requirement.parameters.back().params) {
                                s.fail("E0901",
                                       "a `params` interface requirement is not supported yet",
                                       requirement.parameters.back().span);
                            }
                            if (requirement.receiver_view_written) {
                                s.fail("E0901",
                                       "interface requirements cannot declare a receiver view",
                                       requirement.receiver_view_span);
                            }
                            if (at("{")) {
                                requirement.body = block();
                                requirement.has_default_body = true;
                                requirement.span.end = requirement.body->span.end;
                            } else {
                                requirement.span.end = need(";").span.end;
                            }
                            requirement.async_function = req_async;
                            // A requirement's `<T>` scopes its own signature/body, keeping
                            // interface generics.
                            type_parameter_names.clear();
                            for (const auto& g : interface.generics) {
                                type_parameter_names.push_back(g.name);
                            }
                            interface.requirements.push_back(std::move(requirement));
                        } catch (const Stop&) {
                            // c2 slice 4: a failed member resyncs to the next one; the
                            // interface stays poisoned so impls and uses of it stay quiet.
                            type_parameter_names.clear();
                            for (const auto& g : interface.generics) {
                                type_parameter_names.push_back(g.name);
                            }
                            recover_member(open, member_start);
                            interface.poisoned = interface.placeholder = true;
                        }
                    }
                    type_parameter_names.clear();
                    // An interface cut off by the end of input stays by name, poisoned (D227).
                    if (!at("}")) {
                        interface.poisoned = interface.placeholder = true;
                    }
                    m.interfaces.push_back(std::move(interface));
                    m.interfaces.back().span.end = need("}").span.end;
                    continue;
                }
                bool c_storage = false; // R6a.7 slice 4: `extern C let / var`
                if ((at("extern") || at("export")) && pos + 1 < ts.size() &&
                    ts[pos + 1].kind == Token::Word) {
                    // R6a.1 (spec 14): `extern C fn f(..): R;` / `export C [unsafe] fn f(..) {..}`.
                    // H6.1: `extern <abi> fn` / `export <abi> fn`, any ABI name (spec 15).
                    const auto keyword = take();
                    const auto abi_token = take();
                    f.abi = abi_word(keyword.text, abi_token);
                    c_storage = keyword.text == "extern" && (at("let") || at("var"));
                    if (c_storage && f.abi != Abi::C) {
                        s.fail("E0610",
                               "C storage takes no calling convention: write `extern C " +
                                   peek().text + "`",
                               abi_token.span);
                    }
                    if (!c_storage && !at("fn") &&
                        !(at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "fn")) {
                        s.fail("E0610",
                               "`" + keyword.text + ' ' + abi_token.text + ' ' + peek().text +
                                   "` is not implemented; only C functions and `extern C let / "
                                   "var` are",
                               peek().span);
                    }
                    f.c_abi =
                        keyword.text == "extern" ? Function::CAbi::Extern : Function::CAbi::Export;
                    // Spec 14: an imported call needs an unsafe block, scalars included.
                    f.unsafe_function = f.c_abi == Function::CAbi::Extern;
                    if (!c_storage) {
                        attach_builtins(f.annotations, annotations::CFunction); // R6a.8
                        attach_user_annotations(f.user_annotations);
                    }
                }
                if (!at("fn")) {
                    // R8.5 (spec 12 rule 8): `[pub] thread_local static NAME: T = init;`, one
                    // copy per thread (T need not be Share; no cleanup, E0862).
                    bool per_thread = false;
                    if (at("thread_local") && pos + 1 < ts.size() && ts[pos + 1].text == "static" &&
                        !c_storage) {
                        take();
                        per_thread = true;
                    }
                    if (at("static") && !c_storage) {
                        // H4.3 (spec 12 rule 8): `[pub] static NAME: T = init;`, one global the
                        // program shares; T Share + constant init are checked (E0862).
                        GlobalDeclaration global;
                        global.span.start = declaration_start;
                        take();
                        global.is_static = true;
                        global.per_thread = per_thread;
                        global.public_symbol = f.public_symbol;
                        global.target_conditions = std::move(f.target_conditions);
                        attach_builtins(global.annotations, annotations::Static);
                        for (const auto& a : global.annotations) {
                            if (a.space == "link") {
                                s.fail("E0901",
                                       "@link:: directives on a static are not implemented",
                                       a.span);
                            }
                        }
                        global.name = identifier().text;
                        need(":");
                        global.annotation = type();
                        need("=");
                        global.initializer = expr();
                        global.span.end = need(";").span.end;
                        m.globals.push_back(std::move(global));
                        continue;
                    }
                    if (at("var") || at("let")) {
                        GlobalDeclaration global;
                        global.span.start = declaration_start;
                        global.mutable_binding = take().text == "var";
                        global.public_symbol = f.public_symbol;
                        global.target_conditions = std::move(f.target_conditions);
                        attach_builtins(global.annotations, annotations::Static);
                        for (const auto& a : global.annotations) {
                            if (a.space == "layout" && a.name == "align") {
                                // H4.3: only a `static` has storage to align.
                                s.fail("E0801",
                                       "'@layout::align' attaches to a `static`, not a module "
                                       "let / var",
                                       a.span);
                            }
                            if (!c_storage && a.space == "link" && a.name == "name") {
                                // Spec 15: `@link::name` only on `export` / `extern` items.
                                s.fail("E0801",
                                       "@link::name attaches to extern / export C fn, extern C "
                                       "let / var",
                                       a.span);
                            }
                        }
                        global.name = identifier().text;
                        if (eat(":")) {
                            global.annotation = type();
                        }
                        global.c_extern = c_storage;
                        if (c_storage) {
                            // Spec 14: an imported declaration names its C type and has no
                            // initializer (the storage is defined by the C side).
                            if (!global.annotation) {
                                s.fail("E0603",
                                       "an `extern C " +
                                           std::string(global.mutable_binding ? "var" : "let") +
                                           "` needs its C type: `name: T;`",
                                       peek().span);
                            }
                            if (at("=")) {
                                s.fail("E0603",
                                       "an imported C global has no initializer; the C side "
                                       "defines it",
                                       peek().span);
                            }
                            global.span.end = need(";").span.end;
                            m.globals.push_back(std::move(global));
                            continue;
                        }
                        need("=");
                        global.initializer = expr();
                        global.span.end = need(";").span.end;
                        m.globals.push_back(std::move(global));
                        continue;
                    }
                    if (eat("drop")) {
                        if (f.public_symbol) {
                            s.fail("E0003", "a destructor has no 'pub' modifier", f.span);
                        }
                        f.destructor_target = "<pending>";
                    }
                }
                if (conformance_statement_start() && f.destructor_target.empty()) {
                    // IS1 A1 (spec 20 `conformance_stmt`): `T impl I<..>;` at module scope.
                    // An item that starts with a type name: a type, then keyword `impl`.
                    const Span start = peek().span;
                    // H4.1b (D-H4.2): `Name<T: B, ..>` = a bounded head (marker conditions);
                    // the checker refuses it on any interface but Share / Transfer.
                    std::vector<GenericParam> bounded;
                    Type target;
                    if (bounded_statement_head()) {
                        target = Type{path()};
                        bounded = generic_params();
                    } else {
                        target = type();
                    }
                    const Span target_span{start.start, ts[pos - 1].span.end};
                    if (!eat("impl")) {
                        s.fail("E0003", "expected function or constant declaration", start);
                    }
                    if (f.public_symbol) {
                        s.fail("E0003", "a conformance statement has no 'pub'", f.span);
                    }
                    const size_t first = m.conformances.size();
                    conformance_list(m, target, target_span, true, f.target_conditions);
                    for (size_t k = first; k < m.conformances.size(); ++k) {
                        m.conformances[k].statement_generics = bounded;
                    }
                    const auto semi = need(";");
                    if (m.conformances.size() == first + 1) {
                        m.conformances[first].statement_span = {start.start, semi.span.end};
                    }
                    continue;
                }
                bool written_unsafe = false;
                if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.unsafe_function = true;
                    written_unsafe = true;
                }
                if (at("async") && pos + 1 < ts.size() &&
                    (ts[pos + 1].text == "fn" ||
                     (ts[pos + 1].text == "gen" && pos + 2 < ts.size() &&
                      ts[pos + 2].text == "fn"))) {
                    Span async_gen_span = take().span;
                    if (eat("gen")) {
                        async_gen_span.end = ts[pos - 1].span.end;
                        fail_async_generator(async_gen_span, "`async gen fn` has been removed");
                    }
                    f.async_function = true;
                } else if (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    const Span gen_span = take().span;
                    fail_note("E0901", "`gen fn` has been removed", gen_span,
                              "implement `std::iter::Iterator` with `type Item = ...;` instead");
                }
                if (!at("fn")) {
                    // SA.11 (D-C305): Rust's `impl I for T` / `unsafe impl` is no item: the plain
                    // E0003 plus the AX note naming the Agni conformance form.
                    if (at("impl") ||
                        (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "impl")) {
                        fail_note("E0003", "expected function or constant declaration", peek().span,
                                  "a conformance is declared on the type: `struct T impl I { .. }` "
                                  "(or the statement `T impl I;`, `impl unsafe I` for an unsafe "
                                  "interface) with each method at module scope as `fn T.m`");
                    }
                    static const std::set<std::string> later = {
                        "enum", "drop", "c", "extern", "export", "unsafe", "reflect", "var", "let"};
                    if (later.contains(peek().text)) {
                        s.fail("E0901",
                               "declaration feature '" + peek().text + "' is not implemented",
                               peek().span);
                    }
                    s.fail("E0003", "expected function or constant declaration", peek().span);
                }
                if (f.c_abi == Function::CAbi::None) {
                    // SA.6 slice 3 (D-C296): `@runtime::builtin` on a plain fn.
                    attach_builtins(f.annotations, annotations::Function);
                    if (!f.destructor_target.empty()) {
                        refuse_unattached();
                    } else {
                        attach_user_annotations(f.user_annotations);
                    }
                    f.builtin = std::ranges::any_of(f.annotations, [](const auto& a) {
                        return a.space == "runtime" && a.name == "builtin";
                    });
                    bool task_policy = false;
                    for (const auto& a : f.annotations) {
                        if (a.space == "task") {
                            if (!f.async_function) {
                                s.fail("E0801", directive_name(a) + " attaches to an async fn",
                                       a.span);
                            }
                            if (task_policy) {
                                s.fail("E0803", "choose either @task::local or @task::no_share",
                                       a.span);
                            }
                            task_policy = true;
                        }
                        if (a.space == "codegen" && (a.name == "inline" || a.name == "noinline")) {
                            if (!f.inline_hint.empty() && f.inline_hint != a.name) {
                                s.fail("E0803",
                                       "choose either @codegen::inline or @codegen::noinline",
                                       a.span);
                            }
                            f.inline_hint = a.name;
                        }
                        if (a.space == "codegen" && a.name == "target_feature" && a.text) {
                            f.target_features.push_back(*a.text);
                            f.target_features.insert(f.target_features.end(), a.more_texts.begin(),
                                                     a.more_texts.end());
                        }
                    }
                }
                need("fn");
                size_t definition_qualifiers = 0;
                f.name = path(&definition_qualifiers);
                const size_t owner_start = pos;
                auto owner_args = skip_owner_args();
                std::vector<std::string> respell;
                if (owner_args && !layout && bare_owner_params(owner_start, respell)) {
                    // RF2.d.3 (D1071): `fn List<T>.clear` on `struct List<linear T>` narrows
                    // the member to non-linear T; the checker keeps E0419 for any other owner.
                    const size_t after = pos;
                    pos = owner_start;
                    f.owner_bounds_span = peek().span;
                    f.owner_bounds = generic_params();
                    pos = after;
                } else if (owner_args && bounded_owner_args(owner_start)) {
                    // R5c.1 (D-R5c.11): `fn Slice<T: ops::Eq>.contains` re-spells the owner's
                    // params to add bounds; the checker matches them against the owner.
                    pos = owner_start;
                    f.owner_bounds_span = peek().span;
                    f.owner_bounds = generic_params();
                    owner_args.reset();
                } else if (owner_args && layout) {
                    // R5c.1 slice 3: the formatter keeps a plain `fn Owner<T>.m` (E0419 in the
                    // checker) as written, so its tokens go through the layout as type args
                    // (fmt-cx `type_arguments`).
                    pos = owner_start;
                    type_arguments();
                }
                if (at(".")) {
                    // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
                    // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
                    const size_t tail_start = pos;
                    auto tail = receiver_tail();
                    record_owner_args(m, owner_args, "fn", f.name, tail_start);
                    if (owner_args && !respell.empty()) {
                        m.explicit_owner_args.back().respell = std::move(respell);
                    }
                    if (definition_qualifiers || tail.qualifier) {
                        f.receiver_path = Type{f.name};
                        f.conformance_qualifier = std::move(tail.qualifier);
                    }
                    f.name += '.' + tail.name.text;
                } else if (definition_qualifiers) {
                    s.fail("E0003",
                           "define functions inside their module; members use 'Type.member'",
                           {f.span.start, ts[pos - 1].span.end});
                }
                if (at(".") || at("::")) {
                    s.fail("E0003", "define a member with 'fn Type.member', inside its module",
                           peek().span);
                }
                if (!f.destructor_target.empty()) {
                    f.destructor_target = f.name;
                    f.name = "$drop." + f.name;
                } else {
                    expect(Pending::Kind::Function, f.name); // destructors are never named
                }
                signature(f);
                for (const auto& p : f.parameters) {
                    local_names.push_back(p.name);
                }
                if (f.c_abi == Function::CAbi::Extern && (at("{") || at("=>"))) {
                    // H6.1 (spec 15): the body form `extern <abi> fn f(..) {..}` is a local Agni
                    // fn with a foreign convention (a callback / thunk), safe to call unless
                    // written `unsafe`.
                    f.c_abi = Function::CAbi::Local;
                    f.unsafe_function = written_unsafe;
                }
                if (f.c_abi == Function::CAbi::Extern || f.builtin) {
                    // No body: the symbol comes from another object / library (or the compiler,
                    // `@runtime::builtin`). An empty block keeps passes that walk bodies
                    // uniform; checker + lowering skip it.
                    if (at("{") || at("=>")) {
                        s.fail("E0603", "a `@runtime::builtin` fn has no body; end it with ';'",
                               peek().span);
                    }
                    auto end = need(";");
                    auto empty = make_stmt();
                    empty->kind = Stmt::Block;
                    empty->span = end.span;
                    f.body = std::move(empty);
                    type_parameter_names.clear();
                    f.span.end = end.span.end;
                    m.functions.push_back(std::move(f));
                    continue;
                }
                const size_t resyncs_before = resyncs;
                try {
                    if (at_lazy_body() && portable_signature(f)) {
                        // P2 b4 slice 2: a body the lexer skipped (lex_skipping).
                        const auto skipped = take();
                        auto empty = make_stmt();
                        empty->kind = Stmt::Block;
                        empty->span = skipped.span;
                        f.body = std::move(empty);
                        f.lazy_body = skipped.span;
                        f.body_portable = true;
                    } else if (decl_only_skippable(f) && try_skip_decl_only_body(f)) {
                        // L5.3 Part 1: declaration-only std parse skips balanced `{..}` bodies.
                    } else if (at("=>")) {
                        f.body = expression_body(f);
                    } else {
                        const auto mark = body_mark();
                        f.body = block();
                        f.body_portable = portable_signature(f) && body_unchanged(mark);
                    }
                } catch (const Stop&) {
                    type_parameter_names.clear();
                    if (f.destructor_target.empty()) {
                        partial = std::move(f);
                    }
                    throw;
                }
                type_parameter_names.clear();
                f.partial_body = resyncs != resyncs_before;
                f.span.end = f.body->span.end;
                m.functions.push_back(std::move(f));
            } catch (const Stop&) {
                recover(origin, true);
                keep_failed(m);
            }
        }
        refuse_unattached();
        // R4d d3 slice 4: literal order (`$closure<N>`), so an enclosing closure's body checks
        // (and rewrites the nested literal) before the nested one, which finishes parsing first.
        std::ranges::stable_sort(closures, {}, [](const Function& f) {
            return std::stoul(f.name.substr(std::string_view("$closure").size()));
        });
        for (auto& closure : closures) {
            m.functions.push_back(std::move(closure));
        }
        closures.clear();
        if (range_value_used) {
            m.imports.push_back({lang_item_spec(LangItem::Range).path, range_alias, {}, {}, false});
        }
        if (inclusive_range_used) {
            m.imports.push_back({lang_item_spec(LangItem::RangeInclusive).path,
                                 inclusive_range_alias,
                                 {},
                                 {},
                                 false});
        }
        if (layout_query_used && m.name != "std.memory.core") {
            m.imports.push_back({"std.memory.core.size_of", "$size_of", {}, {}, false});
            m.imports.push_back({"std.memory.core.align_of", "$align_of", {}, {}, false});
            m.imports.push_back({"std.memory.core.offset_of", "$offset_of", {}, {}, false});
        }
        return m;
    }

Function Parser::test_declaration(const Module& m, size_t start,
                              std::vector<TargetPredicate> conditions) {
        Function f;
        f.test = true;
        f.span = {start, start};
        f.target_conditions = std::move(conditions);
        attach_builtins(f.annotations, annotations::Test);
        for (const auto& a : f.annotations) {
            if (a.space == "test" && a.name == "serial") {
                f.test_serial = true;
            } else if (a.space == "test" && a.name == "tag" && a.text) {
                f.test_tags.push_back(*a.text);
                f.test_tags.insert(f.test_tags.end(), a.more_texts.begin(), a.more_texts.end());
            }
        }
        take(); // `test`
        const auto literal = take();
        f.test_name = decode_text(s, literal);
        if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
                return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
            })) {
            s.fail("E0880", "a test name is a non-empty string without control characters",
                   literal.span);
        }
        if (eat("panics")) {
            const auto code = take();
            const bool valid = code.kind == Token::Word && code.text.size() == 5 &&
                               code.text[0] == 'P' &&
                               std::all_of(code.text.begin() + 1, code.text.end(),
                                           [](char c) { return c >= '0' && c <= '9'; });
            if (!valid) {
                s.fail("E0880", "expected a panic code such as P0001 after 'panics'", code.span);
            }
            f.test_panics = code.text;
        }
        size_t tests = 0;
        for (const auto& other : m.functions) {
            tests += other.test ? 1 : 0;
            if (other.test && other.test_name == f.test_name) {
                s.fail("E0880", "duplicate test name '" + f.test_name + "' in this module",
                       literal.span);
            }
        }
        f.name = "$test" + std::to_string(tests);
        const size_t resyncs_before = resyncs;
        f.body = block();
        f.partial_body = resyncs != resyncs_before;
        f.span.end = f.body->span.end;
        return f;
    }

Function Parser::bench_declaration(const Module& m, size_t start,
                               std::vector<TargetPredicate> conditions) {
        Function f;
        f.bench = true;
        f.span = {start, start};
        f.target_conditions = std::move(conditions);
        take(); // `bench`
        const auto literal = take();
        f.test_name = decode_text(s, literal);
        if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
                return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
            })) {
            s.fail("E0880", "a bench name is a non-empty string without control characters",
                   literal.span);
        }
        size_t benches = 0;
        for (const auto& other : m.functions) {
            benches += other.bench ? 1 : 0;
            if (other.bench && other.test_name == f.test_name) {
                s.fail("E0880", "duplicate bench name '" + f.test_name + "' in this module",
                       literal.span);
            }
        }
        f.name = "$bench" + std::to_string(benches);
        signature(f);
        if (!f.generics.empty() || f.parameters.size() != 1 || f.result.form != Type::Named ||
            f.result.name != "void") {
            s.fail("E0880",
                   "a bench takes one parameter `(b: &mut test::Bencher)` and returns void",
                   literal.span);
        }
        const auto saved_locals = local_names;
        local_names.push_back(f.parameters[0].name);
        const size_t resyncs_before = resyncs;
        try {
            f.body = block();
        } catch (...) {
            local_names = saved_locals;
            type_parameter_names.clear();
            throw;
        }
        local_names = saved_locals;
        type_parameter_names.clear();
        f.partial_body = resyncs != resyncs_before;
        f.span.end = f.body->span.end;
        return f;
    }

void Parser::keep_failed(Module& m) {
        const Span span{pending.start, pos > 0 ? ts[pos - 1].span.end : pending.start};
        auto empty_body = [&] {
            auto body = make_stmt();
            body->kind = Stmt::Block;
            body->span = {span.end, span.end};
            return body;
        };
        if (partial) {
            partial->partial_body = true;
            partial->body = empty_body();
            partial->span.end = span.end;
            m.functions.push_back(std::move(*partial));
            partial.reset();
            return;
        }
        switch (pending.kind) {
        case Pending::Kind::None:
            return;
        case Pending::Kind::Function: {
            Function f;
            f.name = pending.name;
            f.span = span;
            f.public_symbol = pending.visible;
            f.result = Type{"void"};
            f.body = empty_body();
            f.target_conditions = std::move(pending.conditions);
            f.poisoned = f.placeholder = true;
            m.functions.push_back(std::move(f));
            return;
        }
        case Pending::Kind::Constant: {
            Constant c{pending.name, {}, Type{}, nullptr, span, pending.visible};
            c.target_conditions = std::move(pending.conditions);
            c.poisoned = c.placeholder = true;
            m.constants.push_back(std::move(c));
            return;
        }
        case Pending::Kind::Alias: {
            TypeAlias alias{pending.name, Type{}, span, pending.visible};
            alias.target_conditions = std::move(pending.conditions);
            alias.poisoned = alias.placeholder = true;
            m.aliases.push_back(std::move(alias));
            return;
        }
        case Pending::Kind::Structure: {
            Structure structure;
            structure.name = pending.name;
            structure.module_name = m.name;
            structure.span = span;
            structure.public_symbol = pending.visible;
            structure.target_conditions = std::move(pending.conditions);
            structure.poisoned = structure.placeholder = true;
            m.structures.push_back(std::move(structure));
            return;
        }
        case Pending::Kind::Enumeration: {
            Enumeration enumeration;
            enumeration.name = pending.name;
            enumeration.module_name = m.name;
            enumeration.span = span;
            enumeration.public_symbol = pending.visible;
            enumeration.target_conditions = std::move(pending.conditions);
            enumeration.poisoned = enumeration.placeholder = true;
            m.enumerations.push_back(std::move(enumeration));
            return;
        }
        }
    }

} // namespace crux::syntax_internal
