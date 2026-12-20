#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Agni {

bool Checker::user_operand(const Type& t) const {
    // D780: the StringView lang item keeps its built-in text operators (`+` fold, slicing).
    // A scalar name is reserved (E0101), so it skips the two program-wide map lookups (P2 a2:
    // every `i32 + i32` paid them, a cache-missing walk that grows with the program).
    return t.form == Type::Named && !t.bits() && !t.string_view() &&
           (program.structures->contains(t.name) || program.enumerations->contains(t.name));
}
// A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
// std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
// the conformances, the right operand's type picks among them. Returns false when the
// operator stays built in. `!=` = `!a.eq(&b)`.
// Search visible statement methods even when a private implementation was
// rejected before registration, so the call retains its E0111 diagnostic.
// Compare the resolved interface, including aliases and re-exports.
std::vector<Function*> Checker::statement_operator_methods(const Type& left, const Interface* interface,
                                                  std::string_view method, const E& operand,
                                                  Span span) {
    if (!interface) {
        return {};
    }
    const bool floating = IsFloatingLiteral(operand);
    const bool integral = !floating && operand->kind == Expr::Integer &&
                          operand->literal == Expr::Literal::Number;
    const auto& homes = reexport_homes();
    std::vector<Function*> found;
    const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit_fn = [&](Function& g) {
            // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
            const bool fits = g.method_type && (*g.method_type == left ||
                                                (floating && g.method_type->floating()) ||
                                                (integral && g.method_type->integer()));
            if (!g.conformance_statement || !fits || g.parameters.size() != 2) {
                return;
            }
            auto* owner = FindDeclaringUnit(program, *home);
            const auto implements = [&](size_t index) {
                if (!owner || index >= home->statement_records.size()) {
                    return false;
                }
                const auto& written = home->statement_records[index].interface_type;
                return FindWrittenInterface(program, *owner, written) == interface;
            };
            if ((implements(*g.conformance_statement) ||
                 std::ranges::any_of(g.also_implements, implements)) &&
                std::ranges::find(found, &g) == found.end()) {
                // As impl_method: a private statement method of another module is E0111,
                // a poisoned one silences the call (D201).
                if (home != &module && !g.public_symbol) {
                    fail_nonthrowing(s, "E0111",
                                     "method '" + g.name + "' is private to module " + home->name,
                                     span);
                    return;
                }
                note_import_use(home);
                if (Function* target = usable(&g)) {
                    found.push_back(target);
                }
            }
        };
        if (ci) {
            for (Function* g : ci->ImplementationsNamed(home, method)) {
                if (DeclarationIndex::IsDeclaredFunction(*home, g)) {
                    visit_fn(*g);
                    if (aborted()) {
                        return {};
                    }
                }
            }
        } else {
            for (auto& g : home->functions) {
                if (g.conformance_statement &&
                    std::string_view(g.name).substr(g.name.rfind('.') + 1) == method) {
                    visit_fn(g);
                    if (aborted()) {
                        return {};
                    }
                }
            }
        }
    }
    return found;
}
// L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
const Type* Checker::flags_element(const Type& type) const {
    if (type.form != Type::Named) {
        return nullptr;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return nullptr;
    }
    const Structure& structure = *found->second;
    if (!program.is_lang_item(LangItem::Flags, &structure) ||
        structure.instance_args.size() != 1) {
        return nullptr;
    }
    return &structure.instance_args[0];
}
// L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
// a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
// order, at most 32 variants). The node becomes that initializer; false = not a flags use.
bool Checker::flag_literal(E& e, const Type& expected) {
    const Type* element = flags_element(expected);
    if (!element) {
        return false;
    }
    const auto variant = variant_named(e->text, e->span, *element, e.get());
    if (aborted() || !variant || variant->first->type != *element) {
        return false; // not a variant of E: the ordinary path reports it
    }
    const Enumeration& enumeration = *variant->first;
    // A bad element enum is reported once per enum (not per literal x variant); the
    // literal then becomes the empty set so no shift by >= 64 is ever computed.
    const auto payload = std::ranges::find_if(enumeration.variants,
                                              [](const auto& v) { return !v.fields.empty(); });
    const bool backed = enumeration.has_backing_int();
    const bool too_many = enumeration.variants.size() > 32;
    const bool bad = backed || payload != enumeration.variants.end() || too_many;
    if (bad && flag_enums_reported.insert(&enumeration).second) {
        if (backed) {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) +
                                 "> requires an unbacked fieldless enum; '" + enumeration.name +
                                 "' has explicit backing type '" +
                                 display_type(*enumeration.repr_type) + "'",
                             e->span);
            return false;
        } else if (payload != enumeration.variants.end()) {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) +
                                 "> needs a fieldless enum; variant '" + payload->name +
                                 "' has a payload",
                             e->span);
            return false;
        } else {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) + "> holds at most 32 variants; " +
                                 display_type(*element) + " has " +
                                 std::to_string(enumeration.variants.size()),
                             e->span);
            return false;
        }
    }
    links_.IndexVariant(e->text, e->span, enumeration, variant->second);
    auto bits = make_expr();
    bits->kind = Expr::Integer;
    bits->literal = Expr::Literal::Number;
    bits->text = bad ? "0" : std::to_string(uint64_t{1} << variant->second);
    bits->span = e->span;
    e->kind = Expr::Initializer;
    e->text.clear();
    e->field_names = {"bits"};
    e->field_indices.clear();
    e->args.clear();
    e->args.push_back(std::move(bits));
    expression(e, expected);
    if (aborted()) {
        return false;
    }
    return true;
}
std::optional<std::pair<LangItem, std::string_view>>
Checker::operator_interface_method(std::string_view op, bool is_unary, bool allow_comparison) {
    if (is_unary) {
        if (op == "-") {
            return std::pair<LangItem, std::string_view>{LangItem::Neg, "neg"};
        }
        if (op == "~") {
            return std::pair<LangItem, std::string_view>{LangItem::BitNot, "bitnot"};
        }
        return std::nullopt;
    }
    static constexpr std::array<
        std::pair<std::string_view, std::pair<LangItem, std::string_view>>, 16>
        table{{{"+", {LangItem::Add, "add"}},
               {"-", {LangItem::Sub, "sub"}},
               {"*", {LangItem::Mul, "mul"}},
               {"/", {LangItem::Div, "div"}},
               {"%", {LangItem::Rem, "rem"}},
               {"&", {LangItem::BitAnd, "bitand"}},
               {"|", {LangItem::BitOr, "bitor"}},
               {"^", {LangItem::BitXor, "bitxor"}},
               {"<<", {LangItem::Shl, "shl"}},
               {">>", {LangItem::Shr, "shr"}},
               {"==", {LangItem::Eq, "eq"}},
               {"!=", {LangItem::Eq, "eq"}},
               {"<", {LangItem::Order, "compare"}},
               {"<=", {LangItem::Order, "compare"}},
               {">", {LangItem::Order, "compare"}},
               {">=", {LangItem::Order, "compare"}}}};
    const size_t limit = allow_comparison ? table.size() : 10;
    for (size_t i = 0; i < limit; ++i) {
        if (table[i].first == op) {
            return table[i].second;
        }
    }
    return std::nullopt;
}
bool Checker::operator_call(E& e, ExpectedType expected) {
    const bool is_unary = e->kind == Expr::Unary;
    // L-6 (D1045): `.a | .b` (or `E.a | E.b`) where a `Flags<E>` is expected: the left
    // variant literal is a one-bit set, so the operator is the set's (no hint: `.a` alone
    // has no type).
    const Type* flag_element = !is_unary && expected ? flags_element(*expected) : nullptr;
    bool flag_left =
        flag_element && e->args[0]->kind == Expr::Variant && e->args[0]->args.empty();
    auto left = flag_left ? std::optional<Type>(*expected) : hint(e->args[0]);
    if (aborted()) {
        return false;
    }
    if (flag_element && left && *left == *flag_element) {
        flag_left = true; // `E.a | ..`: checked as the one-bit set too
        left = *expected;
    }
    // RF2.d.6 (Rhift F-031): `.a | .b | .c` = `(.a | .b) | .c`; the untyped left chain
    // checks as the expected set too (its own left variant then does).
    if (flag_element && !left && e->args[0]->kind == Expr::Binary) {
        flag_left = true;
        left = *expected;
    }
    // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
    // `receiver` re-borrows / copies it out of the reference.
    while (left && left->reference()) {
        left = *left->element;
    }
    // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
    // other operator) through `distinct_compare`; it never dispatches to std::ops.
    // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
    // instance turns a scalar receiver back into the built-in operator (instances.cpp).
    const bool parameter = left && left->form == Type::Parameter;
    // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
    // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
    if (!left && !is_unary &&
        (IsFloatingLiteral(e->args[0]) ||
         (e->args[0]->kind == Expr::Integer && e->args[0]->literal == Expr::Literal::Number))) {
        left = Type{IsFloatingLiteral(e->args[0]) ? "f64" : "i32"}; // an untyped literal
    }
    const std::string_view text = e->text;
    const bool comparison = text == "==" || text == "!=" || text == "<" || text == "<=" ||
                            text == ">" || text == ">="; // Eq / Order take no Rhs
    const bool scalar_left =
        !is_unary && !comparison && left && !parameter && left->form == Type::Named &&
        (left->numeric() || left->name == "bool" || left->character()) && [&] {
            auto right = hint(e->args[1]);
            if (aborted()) {
                return false;
            }
            while (right && right->reference()) {
                right = *right->element;
            }
            return right && user_operand(*right) && !DistinctStructure(program, *right);
        }();
    if (aborted()) {
        return false;
    }
    const bool sv_eq = !is_unary && (text == "==" || text == "!=") && left &&
                       left->string_view() && program.lang_interface(LangItem::Eq) != nullptr;
    if (!left || (!parameter && !scalar_left && !sv_eq && !user_operand(*left)) ||
        DistinctStructure(program, *left) ||
        ((text == "==" || text == "!=") && BackedEnumeration(program, *left))) {
        return false;
    }
    const std::string op = e->text;
    const auto entry = operator_interface_method(op, is_unary, true);
    if (!entry) {
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' cannot be overloaded (spec 11 Operators); " +
                             display_type(*left) + " has no built-in '" + op + "'",
                         e->span);
        return false;
    }
    const auto [role, method] = *entry;
    const auto interface_name = lang_item_spec(role).name();
    const Interface* interface = program.lang_interface(role);
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    if (parameter) {
        if (interface && SatisfiesInterface(program, *left, interface)) {
            Function* bm = bound_method(*left, std::string(method), e->span);
            if (aborted()) {
                return false;
            }
            candidates.push_back(bm);
        }
    } else if (scalar_left) {
        candidates = statement_operator_methods(*left, interface, method, e->args[0], e->span);
        if (aborted()) {
            return false;
        }
    } else if (interface) {
        const bool conditional = program.conformance_conditions.contains({interface, key});
        bool excluded = false;
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                if (conditional &&
                    !SatisfiesInterface(program, *left, interface, &std::get<2>(it->first))) {
                    excluded = true;
                    continue;
                }
                candidates.push_back(it->second.first);
            }
        }
        // R5c.1 slice 3 (D-C294): a conditional conformance answers only the instances
        // meeting its head.
        if (excluded && candidates.empty()) {
            std::string message = "operator '";
            message += op;
            message += "' needs ";
            message += display_type(*left);
            message += " to implement ops::";
            message += interface_name;
            message += "; its conformance holds only when the type arguments meet its bounds";
            fail_nonthrowing(s, "E0414", message, e->span);
            return false;
        }
    }
    const std::string what = "ops::" + std::string(interface_name);
    if (candidates.empty()) {
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' needs " + display_type(*left) + " to implement " +
                             what + " (spec 11 Operators)",
                         e->span);
        return false;
    }
    // Spec 11: concrete comparisons also require equality with Self (D732).
    const bool ordering = role == LangItem::Order;
    if (const Interface* eq = program.lang_interface(LangItem::Eq);
        ordering && eq && !SatisfiesBound(program, *left, eq, {})) {
        fail_nonthrowing(s, "E0102",
                         display_type(*left) +
                             " implements ops::Order but not ops::Eq; Order requires Eq"
                             " (spec 11 Operators)",
                         e->span);
        return false;
    }
    Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
    if (!chosen) {
        // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
        // literal picks the only integer / floating right operand type.
        auto right = hint(e->args[1]);
        if (aborted()) {
            return false;
        }
        while (right && right->reference()) {
            right = *right->element;
        }
        const bool floating = IsFloatingLiteral(e->args[1]);
        const bool integral = !floating && e->args[1]->kind == Expr::Integer &&
                              e->args[1]->literal == Expr::Literal::Number;
        for (auto* f : candidates) {
            const Type& param = f->parameters[1].type;
            Type want = param.reference() ? *param.element : param;
            if (role == LangItem::Eq && TypeMentionsParameter(want)) {
                if (const auto* args = instance_parts(*left).second) {
                    want = substitute_type_params(program, f->generics, *args, want);
                }
            }
            const bool fits = right      ? *right == want
                              : floating ? want.floating()
                              : integral ? want.integer()
                                         : false;
            if (fits) {
                if (chosen) {
                    std::string message = "operator '" + op;
                    message += "': the right operand fits several ";
                    message += what;
                    message += " conformances of ";
                    message += display_type(*left);
                    message += "; give it a type";
                    fail_nonthrowing(s, "E0102", message, e->args[1]->span);
                    return false;
                }
                chosen = f;
            }
        }
        if (!chosen) {
            fail_nonthrowing(s, "E0102",
                             "operator '" + op + "': no " + what + " conformance of " +
                                 display_type(*left) + " takes this right operand" +
                                 (right ? " (" + display_type(*right) + ")" : std::string()),
                             e->args[1]->span);
            return false;
        }
    }
    if (e->args[0]->kind == Expr::PlaceValue && !left->copyable()) {
        fail_nonthrowing(s, "E0102",
                         "compound assignment '" + op + "=' needs a copyable " +
                             display_type(*left) + " (spec 11 Operators); write `a = a " + op +
                             " b`",
                         e->span);
        return false;
    }
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = std::string(method);
    call->span = e->span;
    call->args = std::move(e->args);
    operator_methods[call.get()] = chosen;
    if (flag_left) {
        flag_receivers[call.get()] = *left;
    }
    invalidate_hint(e.get());
    if (op == "!=") {
        e->args.clear();
        e->kind = Expr::Unary;
        e->text = "!";
        e->args.push_back(std::move(call));
    } else if (ordering) {
        // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
        e->args.clear();
        e->kind = Expr::MethodCall;
        e->text = op == "<" ? "is_lt" : op == "<=" ? "is_le" : op == ">" ? "is_gt" : "is_ge";
        e->args.push_back(std::move(call));
    } else {
        e = std::move(call);
    }
    expression_value(e, expected);
    if (aborted()) {
        return false;
    }
    return true;
}
Function* Checker::index_method(const Type& base, LangItem role, std::string_view method,
                       const E& index) {
    const Interface* interface = program.lang_interface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.form == Type::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            Function* bm = bound_method(base, std::string(method), index->span);
            if (aborted()) {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() <= 1) {
        return candidates.empty() ? nullptr : candidates[0];
    }
    // `Index<usize>` + `Index<Key>`: the index operand's type picks; an untyped integer
    // literal picks `usize` (else the only integer Idx).
    auto given = hint(index);
    if (aborted()) {
        return nullptr;
    }
    // `-1` is a unary minus over a literal: still a literal, and only a signed Idx takes it.
    const Expr* operand = index.get();
    const bool negated =
        operand->kind == Expr::Unary && operand->text == "-" && operand->args.size() == 1;
    if (negated) {
        operand = operand->args[0].get();
    }
    const bool literal =
        !given && operand->kind == Expr::Integer && operand->literal == Expr::Literal::Number;
    Function* chosen = nullptr;
    Function* widened = nullptr;
    Function* integral = nullptr;
    for (auto* f : candidates) {
        const Type& want = f->parameters[1].type;
        if (given && *given == want) {
            chosen = f;
        }
        if (given && !widened && index_widens(*given, want)) {
            widened = f;
        }
        if (literal && want.integer() && (!negated || want.signed_int())) {
            if (want.name == (negated ? "isize" : "usize")) {
                chosen = f;
            }
            integral = integral ? integral : f;
        }
    }
    if (!chosen && widened) {
        chosen = widened;
    }
    if (!chosen && literal) {
        chosen = integral;
    }
    if (!chosen) {
        fail_nonthrowing(s, "E0102",
                         "indexing: no ops::" + interface->name + " conformance of " +
                             display_type(base) + " takes this index" +
                             (given ? " (" + display_type(*given) + ")" : std::string()),
                         index->span);
        return nullptr;
    }
    return chosen;
}
bool Checker::index_operator(E& e, const std::optional<Type>& expected) {
    auto base = hint(e->args[0]);
    if (aborted()) {
        return false;
    }
    if (!base && e->args[0]->kind != Expr::ArrayLiteral &&
        e->args[0]->kind != Expr::ArrayRepeat && e->args[0]->kind != Expr::Null) {
        {
            const bool prev_unsized = allow_unsized;
            allow_unsized = true;
            PlaceMark operand{place_operands, e->args[0].get()};
            expression(e->args[0]);
            allow_unsized = prev_unsized;
        }
        if (aborted()) {
            return false;
        }
        e->args[0]->prechecked = true;
        base = e->args[0]->type;
    }
    Function* read = nullptr;
    for (size_t deref_steps = 0;; ++deref_steps) {
        while (base && (base->reference() || base->form == Type::Owner)) {
            base = *base->element;
        }
        if (!base || (base->form != Type::Parameter &&
                      (!user_operand(*base) || DistinctStructure(program, *base)))) {
            return false;
        }
        read = index_method(*base, LangItem::Index, "index", e->args[1]);
        if (aborted()) {
            return false;
        }
        if (read) {
            break;
        }
        if (deref_steps >= max_deref_steps ||
            !lookup_deref_fn(*base, LangItem::Deref, "deref", e->span)) {
            if (aborted()) {
                return false;
            }
            fail_nonthrowing(s, "E0102",
                             "indexing needs " + display_type(*base) +
                                 " to implement ops::Index (spec 11 Operators)",
                             e->span);
            return false;
        }
        if (aborted()) {
            return false;
        }
        if (!e->args[0]->prechecked) {
            {
                const bool prev_unsized = allow_unsized;
                allow_unsized = true;
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
                allow_unsized = prev_unsized;
            }
            if (aborted()) {
                return false;
            }
            e->args[0]->prechecked = true;
        }
        if (!try_deref_step(e->args[0], e->span)) {
            return false;
        }
        e->args[0]->prechecked = true;
        base = e->args[0]->type;
    }
    Function* write = index_method(*base, LangItem::IndexMut, "index_mut", e->args[1]);
    if (aborted()) {
        return false;
    }
    if (write && base->form != Type::Parameter && read->result.element &&
        write->result.element && *read->result.element != *write->result.element) {
        fail_nonthrowing(
            s, "E0102",
            display_type(*base) + ": the ops::IndexMut Output must be the ops::Index one",
            e->span);
        return false;
    }
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = "index";
    call->span = e->span;
    call->args = std::move(e->args);
    if (read->parameters.size() == 2 && read->parameters[1].type == Type{"usize"}) {
        check_index_operand(call->args[1]);
        if (aborted()) {
            return false;
        }
        call->args[1]->prechecked = true;
    }
    operator_methods[call.get()] = read;
    // The Index node itself becomes the Dereference, so place marks on it stay valid.
    e->args.clear();
    e->kind = Expr::Dereference;
    e->args.push_back(std::move(call));
    index_places[e.get()] = write;
    expression_value(e, expected);
    if (aborted()) {
        return false;
    }
    return true;
}
// A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
// `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
// False when there is none or the base is not mutable (the caller reports E0104).
bool Checker::mutable_index(Expr& place) {
    if ((place.kind == Expr::Member || place.kind == Expr::Index) && !place.args.empty() &&
        place.args[0] && !place.args[0]->type.reference()) {
        if (!mutable_index(*place.args[0])) {
            return false;
        }
        place.mutable_place = place.args[0]->mutable_place;
        return true;
    }
    const auto found = index_places.find(&place);
    if (found == index_places.end() || place.mutable_place || place.args.empty()) {
        return false;
    }
    Function* write = found->second;
    Expr& call = *place.args[0];
    const bool is_deref = call.text == "deref";
    if (!write) {
        auto base = call.args.empty() ? Type{} : call.args[0]->type;
        while (base.reference()) {
            base = *base.element;
        }
        fail_nonthrowing(s, "E0104",
                         is_deref ? ("this dereference needs mutable access: " + display_type(base) +
                                     " implements read-only deref without mutable deref")
                                  : ("this `a[i]` needs mutable access: " + display_type(base) +
                                     " implements ops::Index but not ops::IndexMut (spec 11 Operators)"),
                         place.span);
        return false;
    }
    if (call.args.empty() || call.args[0]->kind != Expr::Borrow || call.args[0]->args.empty()) {
        return false;
    }
    Expr& borrow = *call.args[0];
    Expr& base = *borrow.args[0];
    if (!base.mutable_place && !mutable_index(base)) {
        return false;
    }
    if (!base.mutable_place) {
        return false;
    }
    borrow.text = "&mut";
    borrow.type = Type::compose(Type::MutableReference, *borrow.type.element);
    call.text = is_deref ? "deref_mut" : "index_mut";
    call.operands_first = true;
    call.link_name = write->link_name;
    // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
    // count unlike index's is a checker bug: raise it instead of linking the generic body.
    if (call.instance_call && write->generics.size() != call.instance_call->args.size()) {
        std::fputs("internal error: index_mut type parameters differ from index\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (call.instance_call) {
        // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
        auto instance = std::make_shared<InstanceCall>(*call.instance_call);
        instance->generic = write;
        bool concrete = true;
        for (const auto& argument : instance->args) {
            concrete = concrete && !NeedsSubstitution(argument);
        }
        if (concrete) {
            call.link_name = instance_link_name(write->link_name, instance->args);
        }
        call.instance_call = std::move(instance);
        {
            const EffectCaptureScope fx_scope(program);
            if (auto effect = fx_scope.Recorder()) {
                effect->FunctionArgs(SummaryEffect::kWriteInstance, *write, call.instance_call->args, concrete);
            }
        }
    }
    call.bound_interface = write->bound_interface;
    call.bound_arguments = write->bound_arguments;
    call.borrow_source = write->borrow_source;
    call.borrow_field = write->borrow_field;
    call.borrow_carried = write->borrow_carried;
    call.borrow_sources_more = write->borrow_sources_more;
    call.type = Type::compose(Type::MutableReference, *call.type.element);
    operator_methods[&call] = write;
    place.mutable_place = true;
    links_.RefreshDerefNotes(&call);
    return true;
}
Function* Checker::lookup_deref_fn(const Type& base, LangItem role, std::string_view method, Span span,
                          bool fail_ambiguous) {
    const Interface* interface = program.lang_interface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.form == Type::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            Function* bm = bound_method(base, std::string(method), span, nullptr, false);
            if (aborted()) {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method && it->second.first) {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() > 1) {
        if (!fail_ambiguous) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0416",
                         "ambiguous " + interface->name + " conformance on " + display_type(base),
                         span);
        return nullptr;
    }
    return candidates.empty() ? nullptr : candidates[0];
}

bool Checker::try_raw_pointer_deref_step(E& expr, Span span, const std::string& context) {
    while (expr->type.reference() && expr->type.element && expr->type.element->pointer()) {
        dereference_one(expr);
        if (aborted()) {
            return false;
        }
    }
    if (!expr->type.pointer() || !expr->type.element) {
        return false;
    }
    if (expr->type.element->form == Type::Named && expr->type.element->name == "void") {
        return false;
    }
    if (unsafe_depth == 0) {
        record_stop(
            s, diagnostic_rules::error(
                   s, diagnostic_rules::missing_unsafe, span,
                   "dereferencing a raw pointer for " + context +
                       " requires an `unsafe { }` block (the pointer must be valid, aligned and "
                       "point to a live value)",
                   "unsafe-operation",
                   "Verify the operation's safety requirements before introducing an unsafe block."));
        return false;
    }
    if (const auto opaque = program.structures->find(expr->type.element->name);
        expr->type.element->form == Type::Named && opaque != program.structures->end() &&
        opaque->second->c_opaque) {
        fail_nonthrowing(s, "E0607",
                         "dereferencing needs a sized pointee; c opaque type '" +
                             opaque->second->name + "' has no size or value",
                         span);
        return false;
    }
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = expr->span;
    deref->type = *expr->type.element;
    deref->is_place = true;
    deref->mutable_place = (expr->type.form == Type::Pointer);
    deref->args.push_back(std::move(expr));
    expr = std::move(deref);
    return true;
}

bool Checker::try_deref_step(E& receiver_expr, Span span) {
    Type base = receiver_expr->type;
    while (base.reference() || base.form == Type::Owner) {
        base = *base.element;
    }
    Function* read = lookup_deref_fn(base, LangItem::Deref, "deref", span);
    if (aborted() || !read) {
        return false;
    }
    Function* write = lookup_deref_fn(base, LangItem::DerefMut, "deref_mut", span);
    if (aborted()) {
        return false;
    }
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = "deref";
    call->span = receiver_expr->span;
    call->args.push_back(std::move(receiver_expr));
    operator_methods[call.get()] = read;
    links_.RecordSyntheticCall(call.get());
    expression(call);
    if (aborted()) {
        return false;
    }
    if (!call->type.reference() || !call->type.element) {
        fail_nonthrowing(s, "E0102", "deref method must return a reference", span);
        return false;
    }
    if (write) {
        std::optional<Type> write_result;
        if (write->generics.empty()) {
            write_result = write->result;
        } else {
            write_result = method_hint(write, base);
            if (aborted()) {
                return false;
            }
        }
        const bool mismatched_generics =
            call->instance_call && write->generics.size() != call->instance_call->args.size();
        if (mismatched_generics ||
            (base.form != Type::Parameter &&
             (!write_result || write_result->form != Type::MutableReference ||
              !write_result->element || *write_result->element != *call->type.element))) {
            fail_nonthrowing(s, "E0102",
                             display_type(base) +
                                 ": the ops::DerefMut Target must match ops::Deref Target",
                             span);
            return false;
        }
    }
    const Expr* call_ptr = call.get();
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = call->span;
    deref->type = *call->type.element;
    deref->is_place = true;
    deref->mutable_place = false;
    deref->args.push_back(std::move(call));
    index_places[deref.get()] = write;
    links_.RecordDeref(*deref, call_ptr, base);
    receiver_expr = std::move(deref);
    return true;
}

// Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
// right side first (Stmt::value_first).
bool Checker::through_index_mut(const Expr* place) {
    while (place && !place->args.empty()) {
        if (place->kind == Expr::Dereference && place->args[0]->kind == Expr::Call &&
            place->args[0]->operands_first) {
            return true;
        }
        if (place->kind != Expr::Member && place->kind != Expr::Index &&
            place->kind != Expr::Dereference) {
            return false;
        }
        place = place->args[0].get();
    }
    return false;
}
// RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
// (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
// optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
// first would bind `T` to the payload and clash with the arguments.
bool Checker::returns_bare_parameter(const E& e) {
    if (e->kind != Expr::Call || e->type_args || e->text.empty() || scopes.HasLocalRoot(e->text)) {
        return false;
    }
    const auto fn_it = functions.find(e->text);
    const auto* f = fn_it != functions.end() ? fn_it->second : nullptr;
    if (!f && e->text.find('.') != std::string::npos) {
        f = find_function(e->text, e->span);
        if (aborted()) {
            return false;
        }
    }
    if (!f || f->generics.empty() || f->result.form != Type::Parameter ||
        !parameter_index(*f, f->result)) {
        return false;
    }
    // Only when an argument already says `T` is an optional (`&mut s.item` with an optional
    // field); `replace(&mut map_value, move v)` with expected `V?` still wraps the `V`.
    for (size_t i = 0; i < f->parameters.size() && i < e->args.size(); ++i) {
        const auto& p = f->parameters[i].type;
        const bool direct = p.form == Type::Parameter && p.name == f->result.name;
        const bool through = p.reference() && p.element && p.element->form == Type::Parameter &&
                             p.element->name == f->result.name;
        if (!direct && !through) {
            continue;
        }
        auto argument = hint(e->args[i]);
        if (aborted()) {
            return false;
        }
        if (argument && through && argument->reference() && argument->element) {
            argument = *argument->element;
        } else if (through) {
            argument.reset();
        }
        if (argument) {
            return argument->form == Type::Optional;
        }
    }
    return false;
}

}  // namespace Agni
