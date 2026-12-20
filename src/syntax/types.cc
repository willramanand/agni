#include "syntax/parser_internal.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "annotations.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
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
#include "syntax/token.h"

namespace crux::syntax_internal {

Type Parser::type_head(FailsOwner owner) {
        Guard guard(*this);
        if (eat("&")) {
            mark_previous(SyntaxLayout::Prefix);
            auto form = eat("mut") ? Type::MutableReference : Type::SharedReference;
            return Type::compose(form, type_head(owner));
        }
        if (eat("&&")) {
            // CX-279: `&&T` / `&&mut T` in type position is two `&` (the lexer's longest match
            // makes one `&&` token): `& &T` / `& &mut T`, as Rust splits it.
            mark_previous(SyntaxLayout::Prefix);
            auto form = eat("mut") ? Type::MutableReference : Type::SharedReference;
            return Type::compose(Type::SharedReference, Type::compose(form, type_head(owner)));
        }
        if (eat("own")) {
            return Type::compose(Type::Owner, type_head(owner));
        }
        // H2.1a: `const T*` qualifies the innermost pointee: the first `*` suffix is const.
        const bool constant = eat("const");
        std::optional<Token> constant_token;
        if (constant) {
            constant_token = ts[pos - 1];
        }
        bool pending_const = constant;
        bool outer_const = false; // the outermost suffix is the spelled `const` pointer
        auto result = type_atom(owner);
        // Postfix array / pointer suffixes apply left to right: `T[2][3]` is three `T[2]`
        // arrays, `T[4]*` a pointer to an array, `T*[4]` an array of pointers.
        // Each suffix is one nesting level for the shared limit: later passes recurse per level.
        std::deque<Guard> suffix_levels;
        while (at("[") || ((at("*") || at("*=")) && !in_cast_type)) {
            suffix_levels.emplace_back(*this);
            if (at("*=")) {
                // `let q:i32*=p;`: the lexer formed `*=`; take the `*` and leave `=`.
                split_first(SyntaxLayout::Suffix);
                result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                                       std::move(result));
                outer_const = pending_const;
                pending_const = false;
                break;
            }
            if (at("*")) {
                mark(take(), SyntaxLayout::Suffix);
                result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                                       std::move(result));
                outer_const = pending_const;
                pending_const = false;
                continue;
            }
            outer_const = false;
            auto opening = take();
            mark(opening, SyntaxLayout::Tight);
            if (at("]")) {
                s.fail("E0102", "unsized arrays exist only behind views; write Slice<T>",
                       opening.span);
            }
            // The length is a constant expression folded during type resolution; keep its
            // spelling for display before resolution.
            const size_t first = pos;
            std::shared_ptr<const Expr> length;
            {
                AstArenaPauseGuard pause;
                length = to_shared_expr(expr());
            }
            std::string text;
            for (size_t i = first; i < pos; ++i) {
                const auto& piece = ts[i].text;
                if (i > first && piece != ")" && piece != "::" && ts[i - 1].text != "(" &&
                    ts[i - 1].text != "::") {
                    text += ' ';
                }
                text += piece;
            }
            need("]");
            result = Type::array(std::move(result), 0, text);
            result.length_expr = std::move(length);
        }
        if (pending_const) {
            s.fail("E0003", "'const' in a type qualifies a raw pointee; write 'const T*'",
                   constant_token->span);
        }
        spelled_const_pointer = outer_const;
        return result;
    }

std::shared_ptr<const TypeArguments> Parser::type_arguments() {
        Guard guard(*this);
        mark(need("<"), SyntaxLayout::AngleOpen);
        if (at(">")) {
            s.fail("E0003", "a type argument list needs at least one argument", peek().span);
        }
        TypeArguments arguments;
        do {
            TypeArgument argument;
            argument.span.start = peek().span.start;
            if (peek().kind == Token::Number || peek().kind == Token::Char || at("-")) {
                if (at("-")) {
                    mark(peek(), SyntaxLayout::Prefix);
                }
                {
                    AstArenaPauseGuard pause;
                    argument.value = to_shared_expr(pattern_literal());
                }
            } else {
                argument.type = type();
            }
            argument.span.end = ts[pos - 1].span.end;
            arguments.push_back(std::move(argument));
        } while (eat(",") && !at(">"));
        close_angle();
        return std::make_shared<const TypeArguments>(std::move(arguments));
    }

std::vector<GenericParam> Parser::generic_params() {
        std::vector<GenericParam> params;
        if (!at("<")) {
            return params;
        }
        Guard guard(*this);
        mark(take(), SyntaxLayout::AngleOpen);
        if (at(">")) {
            s.fail("E0003", "a generic parameter list needs at least one parameter", peek().span);
        }
        // R4d d5: a later parameter's bound may name an earlier one's associated type
        // (`<I: Iterator, F: Fn(I.Item): bool>`); the caller sets the final list after.
        const auto outer_names = type_parameter_names;
        do {
            GenericParam param;
            // D-C216: `<linear T>` admits linear arguments (a prefix, not a bound). `linear`
            // followed by a name is the prefix; a lone `linear` is a parameter named linear.
            if (at("linear") && !type_remainder && pos + 1 < ts.size() &&
                ts[pos + 1].kind == Token::Word) {
                take();
                param.linear = true;
            }
            // DF.3a (D122): `<ref T>` admits borrowed arguments; `<linear ref T>` both (the
            // order of `linear ref struct`). Same rule: a lone `ref` is a parameter named ref.
            if (at("ref") && !type_remainder && pos + 1 < ts.size() &&
                ts[pos + 1].kind == Token::Word) {
                take();
                param.ref = true;
            }
            if ((param.linear || param.ref) && at("const")) {
                s.fail("E0003",
                       param.ref ? "`ref` does not apply to const parameters"
                                 : "`linear` does not apply to const parameters",
                       peek().span);
            }
            const bool constant = !param.linear && !param.ref && eat("const");
            auto name = identifier();
            param.name = name.text;
            param.span = name.span;
            type_parameter_names.push_back(param.name);
            if (constant) {
                need(":");
                param.const_type = type();
            } else if (eat(":")) {
                do {
                    param.bounds.push_back(path());
                    const auto& bound = param.bounds.back();
                    if (fn_interface_name(bound) && at("(")) {
                        // R4d d3 slice 2 (spec grammar fn_interface): `Fn(A, B): R`.
                        mark(take(), SyntaxLayout::List);
                        std::vector<Type> inputs;
                        if (!at(")")) {
                            do {
                                inputs.push_back(type());
                            } while (eat(",") && !at(")"));
                        }
                        need(")");
                        auto result = callable_result(FailsOwner::Callable);
                        bool lending = false;
                        if (eat("from")) {
                            const auto src = identifier();
                            if (src.text != "self") {
                                diagnostic_rules::fail(
                                    s, diagnostic_rules::borrow_invalid_input, src.span,
                                    "a callable bound 'from' clause only names `self`",
                                    "declare-source",
                                    "Write `from self` to tie the returned borrow to the "
                                    "callable.");
                            }
                            lending = true;
                        }
                        param.fn_bound =
                            Type::function_pointer(std::move(inputs), std::move(result), false);
                        param.fn_bound_lending = lending;
                        param.bound_args.push_back(nullptr);
                        continue;
                    }
                    // c7 slice 5 (D737): `T: ops::Mul<f32>` writes interface args.
                    param.bound_args.push_back(at("<") ? type_arguments() : nullptr);
                } while (eat("+"));
            }
            // R4c c7: `Rhs = Self` default (spec grammar generic_param); interfaces only.
            if (!constant && eat("=")) {
                param.default_type = type();
            }
            params.push_back(std::move(param));
        } while (eat(",") && !at(">"));
        type_parameter_names = outer_names;
        close_angle();
        return params;
    }

bool Parser::type_arguments_follow() const {
        if (type_remainder || !at("<")) {
            return false;
        }
        if (verdicts.empty()) {
            verdicts.assign(ts.size(), 0);
        }
        if (!verdicts[pos]) {
            scan_type_arguments(pos);
        }
        return verdicts[pos] == 1;
    }

void Parser::scan_type_arguments(size_t from) const {
        struct Open {
            size_t at;
            long long height, parens;
        };
        std::deque<Open> open;
        long long height = 0, parens = 0;
        auto fail_all = [&] {
            for (const auto& o : open) {
                verdicts[o.at] = 2;
            }
            open.clear();
        };
        for (size_t i = from; i < ts.size(); ++i) {
            const auto& t = ts[i];
            const auto& x = t.text;
            const auto& before = i > from ? ts[i - 1].text : std::string();
            // The catch-all `else` below fails the same way but must stay last (it tests what the
            // earlier branches did not match), so the two cannot merge.
            // NOLINTNEXTLINE(bugprone-branch-clone)
            if (t.kind == Token::End) {
                fail_all();
            } else if (x == "<") {
                open.push_back({i, height, parens});
                ++height;
            } else if (!x.empty() && x.front() == '>') {
                // `>>` closes two lists; `>=` / `>>=` never end a type-argument list.
                if (x.find_first_not_of('>') != std::string::npos) {
                    fail_all();
                } else {
                    // A `>` inside parentheses opened after a candidate ends that candidate.
                    while (!open.empty() && open.front().parens < parens) {
                        verdicts[open.front().at] = 2;
                        open.pop_front();
                    }
                    height -= static_cast<long long>(x.size());
                    while (!open.empty() && open.back().height >= height) {
                        const auto& o = open.back();
                        bool closes = o.height == height;
                        if (closes) {
                            const auto& next = ts[i + 1].text;
                            // D-C369 (H6.1b): `f<u32>` as a value ends at `;` `,` `)` `]`
                            // (no comparison does: `a < b > ;` is no expression).
                            closes = next == "(" || next == "." || next == "::" || next == "{" ||
                                     next == ";" || next == "," || next == ")" || next == "]";
                        }
                        verdicts[o.at] = closes ? 1 : 2;
                        open.pop_back();
                    }
                }
            } else if (x == "(") {
                // Only a parenthesized type: never a call such as `f(b)`.
                // R4d d2: `fn(` opens a function pointer type's parameters.
                // L2.1: `: (` opens a tuple return type (`fn(): (i32, i32)`).
                // Only `own Fn(..)` is unambiguous. Even `&Fn(x)` can be a borrowed
                // call between two comparisons: `f(a < b, &Fn(x), c > (d))`.
                const bool owned_callback =
                    i >= from + 2 && ts[i - 2].text == "own" && fn_interface_name(before);
                if (before != "<" && before != "," && before != "(" && before != "&" &&
                    before != "mut" && before != "own" && before != "fn" && before != ":" &&
                    before != "fails" && !owned_callback) {
                    fail_all();
                } else {
                    ++parens;
                }
            } else if (x == ")") {
                // A `)` that closes nothing opened after a candidate ends that candidate.
                while (!open.empty() && open.back().parens >= parens) {
                    verdicts[open.back().at] = 2;
                    open.pop_back();
                }
                --parens;
            } else if (x == "-") {
                if ((before != "<" && before != ",") || ts[i + 1].kind != Token::Number) {
                    fail_all();
                }
            } else if (x == "*") {
                // H2.3a: a postfix pointer (`size_of<u8*>()`, `T*?`), never `b * c`: the next
                // token must end or continue a type, not start an operand.
                const auto& next = ts[i + 1].text;
                if (!(next == ">" || next == ">>" || next == "," || next == "*" || next == "?" ||
                      next == "[" || next == ")" || next == "fails")) {
                    fail_all();
                }
            } else if (t.kind == Token::Word) {
                const bool pointee =
                    x == "const" && (before == "<" || before == "," || before == "(" ||
                                     before == ":" || before == "fails");
                // R4d d2: `fn(A): R` in a type argument (`size_of<fn(i32): i32>()`).
                // H9.2: `extern C fn(A): R` too (`lib.symbol<extern C fn(c_int): c_int>(..)`).
                const bool type_start = before == "<" || before == "," || before == "(" ||
                                        before == "&" || before == ":" || before == "fails";
                const bool c_function =
                    i >= 2 && parse_abi(before) && ts[i - 2].text == "extern"; // H6.1: any ABI
                const bool function_type =
                    x == "fn" && ts[i + 1].text == "(" && (type_start || c_function);
                const bool extern_type = x == "extern" && parse_abi(ts[i + 1].text) && type_start;
                if (reserved_word(x) && x != "mut" && x != "own" && x != "fails" && !pointee &&
                    !function_type && !extern_type) {
                    fail_all();
                }
            } else if ((x == ":" && before == ")" && parens >= 0) ||
                       (x == "..." && parens > 0 && (before == "," || before == "(")) ||
                       (x == "." && ts[i + 1].kind == Token::Word &&
                        ((before == "Self" || std::ranges::find(type_parameter_names, before) !=
                                                  type_parameter_names.end()) ||
                         (ts[i + 1].text == "Op" && i >= from + 3 &&
                          ts[i - 1].kind == Token::Word && ts[i - 2].text == "." &&
                          (ts[i - 3].text == "Self" ||
                           std::ranges::find(type_parameter_names, ts[i - 3].text) !=
                               type_parameter_names.end()))))) {
                // R4d d2: a function pointer type's `): R` result. H9.2: a C variadic
                // pointer type's `...` (`extern C fn(A, ...)`). RF2.d.6 (F-045): `B.Cl` an
                // associated type of a type parameter (`ArrayList<B.Cl?>.new()`).
                // L10.10 (D1138): `H.m.Op` / `Self.m.Op` async operation associated type.
            } else if (t.kind != Token::Number && t.kind != Token::Char && x != "::" && x != "," &&
                       x != "&" && x != "?" && x != "[" && x != "]") {
                fail_all();
            }
            if (open.empty()) {
                scanned += i - from + 1;
                return;
            }
        }
        fail_all();
        scanned += ts.size() - from;
    }

Abi Parser::abi_word(const std::string& keyword, const Token& word) {
        if (word.kind == Token::Word) {
            if (const auto abi = parse_abi(word.text)) {
                return *abi;
            }
            if (word.text == "stdcall" || word.text == "fastcall" || word.text == "thiscall" ||
                word.text == "cdecl") {
                const std::string note = "`" + word.text +
                                         "` is a 32-bit x86 convention; on x86-64 this is C: "
                                         "write `" +
                                         keyword + " C`";
                fail_note("E0608", "unsupported calling convention '" + word.text + "'", word.span,
                          note.c_str());
            }
            if (word.text == "interrupt") {
                s.fail("E0608", "calling convention 'interrupt' is not implemented yet", word.span);
            }
        }
        s.fail("E0608",
               "unsupported calling convention '" + word.text +
                   "'; known: C, sysv64, win64, efiapi, vectorcall",
               word.span);
    }

Type Parser::callable_result(FailsOwner owner) {
        if (!eat(":")) {
            return Type{"void"};
        }
        auto result = type(FailsOwner::Enclosing);
        if (owner == FailsOwner::Callable && eat("fails")) {
            result = Type::result(std::move(result), type());
        }
        return result;
    }

Type Parser::type_atom(FailsOwner owner) {
        if (eat("(")) {
            // D591: `x as (u8*)` parses the pointer suffix; the checker refuses the cast.
            CastTypeScope scope(*this, false);
            if (at(")")) {
                s.fail("E0003", "empty tuple type '()' does not exist; use 'void'", peek().span);
            }
            const auto reject_named_element = [&] {
                if (peek().kind == Token::Word && !reserved_word(peek().text) &&
                    pos + 1 < ts.size() && ts[pos + 1].text == ":") {
                    fail_note("E0003", "tuple elements cannot be named", peek().span,
                              "use a struct for named fields");
                }
            };
            reject_named_element();
            auto first = type();
            if (eat(",")) {
                if (at(")")) {
                    s.fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
                           peek().span);
                }
                std::vector<Type> elements;
                elements.push_back(std::move(first));
                while (!at(")")) {
                    reject_named_element();
                    elements.push_back(type());
                    if (!eat(",")) {
                        break;
                    }
                }
                need(")");
                return Type::tuple(std::move(elements));
            }
            need(")");
            return first;
        }
        bool c_abi = false;
        Abi abi = Abi::C;
        if (at("extern")) {
            // R6a.7: `extern C fn(A): R`, a C-convention code pointer; H6.1: any ABI name.
            take();
            abi = abi_word("extern", take());
            if (!at("fn")) {
                s.fail("E0003",
                       std::string("expected 'fn' after 'extern ") + abi_name(abi) + "' in a type",
                       peek().span);
            }
            c_abi = true;
        }
        if (at("fn")) {
            // R4d d2 (spec 11 Function pointers): `fn(A, B): R`; the result binds the rest of
            // the type (`fn(): i32?` returns `i32?`): parenthesize to suffix the pointer.
            take();
            mark(need("("), SyntaxLayout::List);
            std::vector<Type> params;
            bool variadic = false;
            if (!at(")")) {
                do {
                    if (at("...")) {
                        // H9.1a (D-C78): `extern C fn(A, ...)`, call-only (dlsym'd variadics).
                        const auto dots = take();
                        if (!c_abi || abi != Abi::C) {
                            s.fail("E0871",
                                   "`...` is only allowed in an `extern C fn(..)` pointer type",
                                   dots.span);
                        }
                        if (!at(")")) {
                            s.fail("E0871", "`...` must be the last parameter", peek().span);
                        }
                        variadic = true;
                        break;
                    }
                    params.push_back(type());
                } while (eat(",") && !at(")"));
            }
            need(")");
            if (at("[") || at("?") || at("*")) {
                // D743: a suffix after `fn(..)` never applies to the pointer itself, with or
                // without a result (`fn(): i32[2]` returns `i32[2]`).
                s.fail("E0003",
                       "parenthesize a function pointer type before a suffix: write "
                       "'(fn(..))[N]'",
                       peek().span);
            }
            return Type::function_pointer(std::move(params), callable_result(owner), c_abi,
                                          variadic, abi);
        }
        const auto path_start = peek().span.start;
        if (fn_interface_name(peek().text) && pos + 1 < ts.size() && ts[pos + 1].text == "(") {
            // R4d d3 slice 3 (D748): `Fn(A): R` as a type (the referent of `&Fn(A): R`).
            const std::string kind = take().text;
            mark(need("("), SyntaxLayout::List);
            std::vector<Type> params;
            if (!at(")")) {
                do {
                    params.push_back(type());
                } while (eat(",") && !at(")"));
            }
            need(")");
            Type res = callable_result(owner);
            bool transfer = false;
            if (eat("+")) {
                const Span plus_span = ts[pos - 1].span;
                const std::string marker = path();
                if (marker != "Transfer") {
                    s.fail("E0102", "expected 'Transfer' after '+' in callable type", plus_span);
                }
                transfer = true;
            }
            return Type::fn_interface_type(kind, std::move(params), std::move(res), transfer);
        }
        size_t qualifiers = 0;
        auto name = path(&qualifiers);
        if (layout) {
            layout->type_paths.push_back({path_start, ts[pos - 1].span.end});
        }
        // R4c c2 (spec 11): `Self.Name` (or `T.Name` for a type parameter) names an associated
        // type. Stop before `.{` so `self: &mut T.{...}` leaves `.{` for the receiver-view parser.
        // L10.10 (D1138): `<H: Handler>` async method operation associated type `H.m.Op` /
        // `Self.m.Op`.
        const bool rv_brace = at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{";
        if (!rv_brace && at(".") && qualifiers == 0 &&
            (name == "Self" ||
             std::ranges::find(type_parameter_names, name) != type_parameter_names.end())) {
            take();
            name += '.' + identifier().text;
            if (at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "Op") {
                take();
                name += '.' + identifier().text;
            }
        }
        if (at(".") && !(at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{")) {
            s.fail("E0003", "module-qualified types use '::', not '.'", peek().span);
        }
        if (name == "Result") {
            mark(need("<"), SyntaxLayout::AngleOpen);
            auto value = type();
            need(",");
            auto error = type();
            close_angle();
            return Type::result(std::move(value), std::move(error));
        }
        if (name == "Slice" || name == "SliceMut") {
            // Compiler-known views: internally a shared or mutable reference to an unsized array.
            mark(need("<"), SyntaxLayout::AngleOpen);
            auto element = type();
            close_angle();
            return Type::compose(name == "Slice" ? Type::SharedReference : Type::MutableReference,
                                 Type::array(std::move(element), Type::unsized));
        }
        Type result{name};
        if (at("<")) {
            result.args = type_arguments();
        }
        return result;
    }

Type Parser::type(FailsOwner owner) {
        Guard guard(*this);
        auto result = type_head(owner);
        if (spelled_const_pointer && at("?")) {
            s.fail("E0003", "parenthesize a const pointer before '?': write '(const T*)?'",
                   peek().span);
        }
        if (eat("?")) {
            mark_previous(SyntaxLayout::Suffix);
            result = Type::compose(Type::Optional, std::move(result));
        }
        if (at("?") || at("??")) {
            s.fail("E0003", "repeated optional suffixes are forbidden", peek().span);
        }
        if ((at("*") && !in_cast_type) || at("[")) {
            s.fail("E0003", "parenthesize an optional before applying a pointer or array suffix",
                   peek().span);
        }
        if (at("<")) {
            s.fail("E0901", "generic types are not implemented", peek().span);
        }
        return result;
    }

void Parser::signature(Function& f) {
        std::string sealed_owner_name;
        const std::vector<std::string>* implicit_owner_names = nullptr;
        if (!f.closure) {
            std::string owner = f.name.starts_with("$drop.") ? f.name.substr(6) : f.name;
            const auto dot = owner.find('.');
            owner = dot == std::string::npos ? std::string() : owner.substr(0, dot);
            if (!owner.empty()) {
                implicit_owner_names = owner_params(owner);
                if (!implicit_owner_names && !f.conformance_statement && !f.conformance_qualifier &&
                    f.destructor_target.empty() &&
                    (owner == "Slice" || owner == "SliceMut" || owner == "Option" ||
                     owner == "Result")) {
                    sealed_owner_name = owner;
                }
            }
        }
        // Closure annotations are inside the enclosing type scope, including projections.
        if (!f.closure) {
            type_parameter_names.clear();
        }
        if (implicit_owner_names) {
            type_parameter_names.insert(type_parameter_names.end(), implicit_owner_names->begin(),
                                        implicit_owner_names->end());
        } else if (!sealed_owner_name.empty()) {
            type_parameter_names.push_back("T");
            if (sealed_owner_name == "Result") {
                type_parameter_names.push_back("E");
            }
        }
        f.generics = generic_params();
        enclosing_generics.clear();
        if (!sealed_owner_name.empty()) {
            if (!f.owner_bounds.empty()) {
                enclosing_generics = f.owner_bounds;
            } else {
                GenericParam t;
                t.name = "T";
                t.span = f.span;
                enclosing_generics.push_back(std::move(t));
                if (sealed_owner_name == "Result") {
                    GenericParam e;
                    e.name = "E";
                    e.span = f.span;
                    enclosing_generics.push_back(std::move(e));
                }
            }
        }
        enclosing_generics.insert(enclosing_generics.end(), f.generics.begin(), f.generics.end());
        if (!f.closure) {
            type_parameter_names.clear();
        }
        for (const auto& g : f.generics) {
            type_parameter_names.push_back(g.name);
        }
        // RF2.d.2 (F-030): a method's implicit owner params (`fn Core.get(..): &B.Device`).
        if (implicit_owner_names) {
            type_parameter_names.insert(type_parameter_names.end(), implicit_owner_names->begin(),
                                        implicit_owner_names->end());
        } else if (!sealed_owner_name.empty()) {
            type_parameter_names.push_back("T");
            if (sealed_owner_name == "Result") {
                type_parameter_names.push_back("E");
            }
        }
        mark(need("("), SyntaxLayout::List);
        if (!at(")")) {
            do {
                if (at("...")) {
                    // H9.1a (spec 14, D-C65): `...` ends an `extern C fn` import's parameters;
                    // Agni defines no variadic C functions (va_list deferred, E0871).
                    const auto dots = take();
                    if (f.c_abi != Function::CAbi::Extern) {
                        s.fail("E0871",
                               "`...` is only allowed on an `extern C fn` import (Agni defines "
                               "no C variadic functions; take a `params name: Slice<T>` or a "
                               "`Slice` parameter instead)",
                               dots.span);
                    }
                    f.c_variadic = true;
                    if (!at(")")) {
                        s.fail("E0871", "`...` must be the last parameter", peek().span);
                    }
                    break;
                }
                // R5.8a (D615): `params` is contextual: a keyword only before a parameter name.
                const bool variadic = at("params") && pos + 1 < ts.size() && !type_remainder &&
                                      ts[pos + 1].kind == Token::Word &&
                                      !reserved_word(ts[pos + 1].text);
                if (!f.parameters.empty() && f.parameters.back().params) {
                    s.fail("E0124", "a `params` parameter must be the last parameter",
                           f.parameters.back().span);
                }
                if (variadic) {
                    take();
                }
                // L10.4: `pin` is contextual before `var` or a parameter name (`pin self`,
                // `pin slot`, `pin var slot`, `var pin slot`); a bare `pin: T` / `var pin: T`
                // keeps `pin` as a valid parameter identifier.
                auto is_pin_mod_start = [&](bool allow_var) -> bool {
                    if (!at("pin") || type_remainder || pos + 1 >= ts.size()) {
                        return false;
                    }
                    const auto& next = ts[pos + 1];
                    if (next.kind == Token::Word && !reserved_word(next.text)) {
                        return true;
                    }
                    if (allow_var && next.text == "var" && pos + 2 < ts.size() &&
                        ts[pos + 2].kind == Token::Word && !reserved_word(ts[pos + 2].text)) {
                        return true;
                    }
                    return false;
                };
                bool pinning = false;
                std::optional<Span> pin_span;
                if (is_pin_mod_start(true)) {
                    pinning = true;
                    pin_span = take().span;
                    if (is_pin_mod_start(true)) {
                        const Token dup = take();
                        s.fail("E0003", "duplicate `pin` parameter modifier", dup.span);
                    }
                }
                bool mut = eat("var");
                if (at("pin") && !type_remainder && pos + 1 < ts.size() &&
                    ts[pos + 1].kind == Token::Word && !reserved_word(ts[pos + 1].text)) {
                    const Token tok = take();
                    if (pinning) {
                        s.fail("E0003", "duplicate `pin` parameter modifier", tok.span);
                    }
                    pinning = true;
                    pin_span = tok.span;
                    if (is_pin_mod_start(false)) {
                        const Token dup = take();
                        s.fail("E0003", "duplicate `pin` parameter modifier", dup.span);
                    }
                }
                if (pinning && at("params") && pos + 1 < ts.size() &&
                    ts[pos + 1].kind == Token::Word && !reserved_word(ts[pos + 1].text)) {
                    s.fail("E0003", "`pin` cannot be combined with `params`", peek().span);
                }
                auto name = identifier();
                Type ty{""};
                if (f.closure && !at(":")) {
                    // L7.3: closure parameter type may be omitted and filled from immediate
                    // context in the checker.
                } else {
                    need(":");
                    ty = type();
                }
                if (!f.closure && f.c_abi == Function::CAbi::None && ty.fn_interface()) {
                    // L7.3 (D4.1): bare `f: FnMut(A): R` / `Fn` / `FnOnce` desugars to an
                    // anonymous callable generic bound appended after explicit type params.
                    GenericParam gp;
                    gp.name = "$Fn" + std::to_string(f.generics.size());
                    gp.span = name.span;
                    std::string kind = ty.name.str();
                    if (const auto paren = kind.find('('); paren != std::string::npos) {
                        kind.resize(paren);
                    }
                    gp.bounds.push_back(std::move(kind));
                    gp.bound_args.push_back(nullptr);
                    gp.fn_bound = Type::function_pointer(*ty.params, *ty.element, false);
                    if (eat("from")) {
                        const auto src = identifier();
                        if (src.text != "self") {
                            diagnostic_rules::fail(
                                s, diagnostic_rules::borrow_invalid_input, src.span,
                                "a callable bound 'from' clause only names `self`",
                                "declare-source",
                                "Write `from self` to tie the returned borrow to the callable.");
                        }
                        gp.fn_bound_lending = true;
                    }
                    f.generics.push_back(std::move(gp));
                    enclosing_generics.push_back(f.generics.back());
                    type_parameter_names.push_back(f.generics.back().name);
                    ty = Type{f.generics.back().name};
                }
                if (!ty.name.empty() && at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{") {
                    if (!f.parameters.empty() || name.text != "self") {
                        s.fail("E0102",
                               "a field-scoped receiver view `.{..}` is only allowed on the "
                               "`self` parameter",
                               peek().span);
                    }
                    if (!ty.reference()) {
                        s.fail("E0201",
                               "a field-scoped receiver view `.{..}` requires `self: &T` or "
                               "`self: &mut T`",
                               peek().span);
                    }
                    if (f.receiver_view_written) {
                        s.fail("E0003", "duplicate receiver view", peek().span);
                    }
                    const size_t rv_start = take().span.start; // '.'
                    const Token open = need("{");
                    mark(open, SyntaxLayout::List);
                    f.receiver_view_written = true;
                    f.receiver_view_span = {rv_start, open.span.end};
                    if (!at("}")) {
                        do {
                            bool explicit_shared = false;
                            bool explicit_mut = false;
                            if (eat("&")) {
                                mark_previous(SyntaxLayout::Prefix);
                                explicit_shared = true;
                            } else if (eat("mut")) {
                                explicit_mut = true;
                            }
                            if (ty.form == Type::SharedReference && explicit_mut) {
                                s.fail("E0201",
                                       "cannot request exclusive field access in a shared "
                                       "'&T.{...}' receiver view",
                                       ts[pos - 1].span);
                            }
                            std::string entry =
                                (ty.form == Type::MutableReference && !explicit_shared) ? "mut:"
                                                                                        : "&:";
                            entry += identifier().text;
                            while (eat(".")) {
                                entry += '.';
                                entry += identifier().text;
                            }
                            f.receiver_view_entries.push_back(std::move(entry));
                        } while (eat(",") && !at("}"));
                    }
                    const Token close = need("}");
                    f.receiver_view_span.end = close.span.end;
                }
                if (variadic && !(ty.slice() && ty.form == Type::SharedReference)) {
                    s.fail("E0124",
                           ty.slice() ? "a `params` parameter cannot be `SliceMut<T>` (the "
                                        "caller's temp array is invisible; take an explicit "
                                        "`SliceMut<T>` parameter)"
                                      : "a `params` parameter must have type `Slice<T>`",
                           name.span);
                }
                if (pinning) {
                    if (variadic) {
                        s.fail("E0003", "`pin` cannot be combined with `params`", *pin_span);
                    }
                    if (f.c_abi != Function::CAbi::None) {
                        s.fail("E0003",
                               "`pin` parameters are not supported on foreign ABI functions",
                               *pin_span);
                    }
                    if (!ty.name.empty() && ty.form != Type::MutableReference) {
                        s.fail("E0211",
                               "`pin` is only allowed on `&mut` parameters (for example `pin self: "
                               "&mut Self`)",
                               *pin_span);
                    }
                }
                Parameter parsed_param;
                parsed_param.name = name.text;
                parsed_param.type = ty;
                parsed_param.span = name.span;
                parsed_param.mutable_binding = mut;
                parsed_param.params = variadic;
                parsed_param.pinning = pinning;
                f.parameters.push_back(std::move(parsed_param));
            } while (eat(",") && !at(")"));
        }
        need(")");
        if (!f.destructor_target.empty() && (at(":") || at("fails"))) {
            s.fail("E0210", "a destructor has an implicit void result and cannot fail",
                   peek().span);
        }
        f.infer_closure_result = f.closure && at("=>");
        const bool had_explicit_result = eat(":");
        if (had_explicit_result) {
            f.result = type(FailsOwner::Enclosing);
        }
        if (at("fails")) {
            take();
            f.result = Type::result(std::move(f.result), type());
        } else if (f.closure && !had_explicit_result && !f.infer_closure_result) {
            // L7.3: `{ ... }` closure without `: R` may fill return type from immediate context,
            // defaulting to `void` when no concrete return type is supplied.
            f.result = Type{""};
        }
        if (eat("from")) {
            if (!f.destructor_target.empty()) {
                s.fail("E0210", "a destructor cannot declare a returned-borrow source", f.span);
            }
            f.borrow_from = identifier().text;
            // R4b b7: `from self.text` names a field path of a ref struct input.
            while (eat(".")) {
                f.borrow_from_fields.push_back(identifier().text);
            }
            // R4-14 (D949): `from a, b` = the union of the listed inputs' loans.
            while (eat(",")) {
                f.borrow_from_more.push_back(identifier().text);
                if (!f.borrow_from_fields.empty() || at(".")) {
                    diagnostic_rules::fail(
                        s, diagnostic_rules::borrow_mixed_source_path, f.span,
                        "a 'from' field path requires a single source", "declare-source",
                        "Name one field path or list whole borrowed inputs.", f.borrow_from);
                }
            }
        }
    }

AssociatedType Parser::associated_type(bool defined) {
        AssociatedType a;
        auto name = identifier();
        a.name = name.text;
        a.span = name.span;
        if (!defined && eat(":")) {
            // R4-2 (D1013): `type Name: B1 + B2;` = the bounds of a parameter named Name.
            GenericParam bound;
            bound.name = a.name;
            bound.span = name.span;
            do {
                bound.bounds.push_back(path());
                bound.bound_args.push_back(at("<") ? type_arguments() : nullptr);
            } while (eat("+"));
            a.bound.push_back(std::move(bound));
        }
        if (defined) {
            need("=");
            a.type = type();
        }
        a.span.end = need(";").span.end;
        return a;
    }

void Parser::conformance_list(Module& m, const Type& target, Span target_span, bool statement,
                          const std::vector<TargetPredicate>& conditions,
                          std::optional<size_t> owner, bool owner_enumeration) {
        do {
            ConformanceDecl c;
            c.owner = owner;
            c.owner_enumeration = owner_enumeration;
            c.target = target;
            c.target_span = target_span;
            c.statement = statement;
            c.target_conditions = conditions;
            c.span.start = peek().span.start;
            const bool saw_unsafe = eat("unsafe");
            const bool saw_not = eat("not");
            if (saw_unsafe && saw_not) {
                s.fail("E0003",
                       "'impl unsafe not' is invalid; remove 'unsafe' (opting out is always safe)",
                       {c.span.start, ts[pos - 1].span.end});
            }
            if (saw_not && eat("unsafe")) {
                s.fail("E0003", "'impl not unsafe' is invalid; write `impl not <Marker>`",
                       {c.span.start, ts[pos - 1].span.end});
            }
            c.unsafe_marker = saw_unsafe;
            c.negated = saw_not;
            c.interface_span = peek().span;
            c.interface_type = type();
            c.interface_span.end = ts[pos - 1].span.end;
            c.span.end = c.interface_span.end;
            m.conformances.push_back(std::move(c));
        } while (eat(","));
    }

bool Parser::qualifier_follows() const {
        long long angle_depth = 0;
        for (size_t i = pos; i < ts.size(); ++i) {
            const auto& x = ts[i].text;
            if (ts[i].kind == Token::End || x == "(" || x == ")" || x == "{" || x == "}" ||
                x == ";" || x == "=") {
                return false;
            }
            if (x == "<") {
                ++angle_depth;
            } else if (!x.empty() && x.front() == '>') {
                if (x.find_first_not_of('>') != std::string::npos) {
                    return false;
                }
                angle_depth -= static_cast<long long>(x.size());
                if (angle_depth < 0) {
                    return false;
                }
                if (angle_depth == 0) {
                    return i + 1 < ts.size() && ts[i + 1].text == ".";
                }
            }
        }
        return false;
    }

bool Parser::bare_owner_params(size_t from, std::vector<std::string>& names) const {
        names.clear();
        if (pos < from + 3 || ts[from].text != "<" || ts[pos - 1].text != ">") {
            return false;
        }
        for (size_t i = from + 1; i + 1 < pos; ++i) {
            const bool name_slot = (i - from) % 2 == 1;
            if (name_slot ? ts[i].kind != Token::Word : ts[i].text != ",") {
                names.clear();
                return false;
            }
            if (name_slot) {
                names.push_back(ts[i].text);
            }
        }
        if ((pos - from) % 2 == 0) {
            names.clear();
            return false;
        }
        return true;
    }

bool Parser::bounded_owner_args(size_t from) const {
        int nesting = 0;
        for (size_t i = from; i < pos; ++i) {
            const auto& t = ts[i].text;
            nesting += t == "<" ? 1 : t == ">" ? -1 : t == ">>" ? -2 : 0;
            if (nesting == 1 && t == ":") {
                return true;
            }
        }
        return false;
    }

std::optional<Span> Parser::skip_owner_args() {
        if (!at("<")) {
            return std::nullopt;
        }
        constexpr int max_depth = 64;
        int nesting = 0;
        for (size_t i = pos; i < ts.size() && ts[i].kind != Token::End; ++i) {
            const auto& t = ts[i].text;
            if (t == "<") {
                ++nesting;
            } else if (t == ">") {
                --nesting;
            } else if (t == ">>") {
                nesting -= 2;
            } else if (t == ";" || t == "{" || t == "}" || t == "(" || t == "=") {
                return std::nullopt;
            }
            if (nesting > max_depth || nesting < 0) {
                return std::nullopt;
            }
            if (nesting == 0) {
                if (i + 1 >= ts.size() || ts[i + 1].text != ".") {
                    return std::nullopt;
                }
                const Span span{ts[pos].span.start, ts[i].span.end};
                pos = i + 1;
                return span;
            }
        }
        return std::nullopt;
    }

std::string Parser::written_tokens(size_t from) const {
        std::string text;
        for (size_t i = from; i < pos; ++i) {
            if (i > from && (ts[i].span.start > ts[i - 1].span.end || ts[i - 1].text == ",")) {
                text += ' ';
            }
            text += ts[i].text;
        }
        return text;
    }

void Parser::record_owner_args(Module& m, std::optional<Span> args, const std::string& keyword,
                           const std::string& owner, size_t tail_start) {
        if (args) {
            std::string path; // a module path as written: `q::Holder` (paths parse dotted)
            for (const char c : owner) {
                path += c == '.' ? std::string("::") : std::string(1, c);
            }
            m.explicit_owner_args.push_back(
                {path, keyword + ' ' + path + written_tokens(tail_start), *args, {}});
        }
    }

Parser::ReceiverTail Parser::receiver_tail() {
        need(".");
        ReceiverTail tail;
        auto first = member_name();
        std::string path = first.text;
        bool module_qualified = false;
        while (eat("::")) {
            path += '.' + identifier().text;
            module_qualified = true;
        }
        if (!module_qualified && !at(".") && !(at("<") && qualifier_follows())) {
            tail.name = std::move(first);
            return tail;
        }
        Type qualifier{path};
        if (at("<")) {
            qualifier.args = type_arguments();
        }
        tail.qualifier = std::move(qualifier);
        need(".");
        tail.name = member_name();
        return tail;
    }

} // namespace crux::syntax_internal
