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
    return t.m_Form == Type::Form::Named && !t.Bits() && !t.StringView() &&
           (program.m_Structures->contains(t.m_Name) || program.m_Enumerations->contains(t.m_Name));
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
    const bool integral = !floating && operand->m_Kind == Expr::Kind::Integer &&
                          operand->m_Literal == Expr::Literal::Number;
    const auto& homes = reexport_homes();
    std::vector<Function*> found;
    const auto* ci = program.m_CheckIndex ? program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit_fn = [&](Function& g) {
            // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
            const bool fits = g.m_MethodType && (*g.m_MethodType == left ||
                                                (floating && g.m_MethodType->Floating()) ||
                                                (integral && g.m_MethodType->Integer()));
            if (!g.m_ConformanceStatement || !fits || g.m_Parameters.size() != 2) {
                return;
            }
            auto* owner = FindDeclaringUnit(program, *home);
            const auto implements = [&](size_t index) {
                if (!owner || index >= home->m_StatementRecords.size()) {
                    return false;
                }
                const auto& written = home->m_StatementRecords[index].m_InterfaceType;
                return FindWrittenInterface(program, *owner, written) == interface;
            };
            if ((implements(*g.m_ConformanceStatement) ||
                 std::ranges::any_of(g.m_AlsoImplements, implements)) &&
                std::ranges::find(found, &g) == found.end()) {
                // As impl_method: a private statement method of another module is E0111,
                // a poisoned one silences the call (D201).
                if (home != &module && !g.m_PublicSymbol) {
                    fail_nonthrowing(s, "E0111",
                                     "method '" + g.m_Name + "' is private to module " + home->m_Name,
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
            for (auto& g : home->m_Functions) {
                if (g.m_ConformanceStatement &&
                    std::string_view(g.m_Name).substr(g.m_Name.rfind('.') + 1) == method) {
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
    if (type.m_Form != Type::Form::Named) {
        return nullptr;
    }
    const auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end()) {
        return nullptr;
    }
    const Structure& structure = *found->second;
    if (!program.IsLangItem(LangItem::Flags, &structure) ||
        structure.m_InstanceArgs.size() != 1) {
        return nullptr;
    }
    return &structure.m_InstanceArgs[0];
}
// L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
// a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
// order, at most 32 variants). The node becomes that initializer; false = not a flags use.
bool Checker::flag_literal(E& e, const Type& expected) {
    const Type* element = flags_element(expected);
    if (!element) {
        return false;
    }
    const auto variant = variant_named(e->m_Text, e->m_Span, *element, e.Get());
    if (aborted() || !variant || variant->first->m_Type != *element) {
        return false; // not a variant of E: the ordinary path reports it
    }
    const Enumeration& enumeration = *variant->first;
    // A bad element enum is reported once per enum (not per literal x variant); the
    // literal then becomes the empty set so no shift by >= 64 is ever computed.
    const auto payload = std::ranges::find_if(enumeration.m_Variants,
                                              [](const auto& v) { return !v.m_Fields.empty(); });
    const bool backed = enumeration.HasBackingInt();
    const bool too_many = enumeration.m_Variants.size() > 32;
    const bool bad = backed || payload != enumeration.m_Variants.end() || too_many;
    if (bad && flag_enums_reported.insert(&enumeration).second) {
        if (backed) {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) +
                                 "> requires an unbacked fieldless enum; '" + enumeration.m_Name +
                                 "' has explicit backing type '" +
                                 display_type(*enumeration.m_ReprType) + "'",
                             e->m_Span);
            return false;
        } else if (payload != enumeration.m_Variants.end()) {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) +
                                 "> needs a fieldless enum; variant '" + payload->m_Name +
                                 "' has a payload",
                             e->m_Span);
            return false;
        } else {
            fail_nonthrowing(s, "E0102",
                             "Flags<" + display_type(*element) + "> holds at most 32 variants; " +
                                 display_type(*element) + " has " +
                                 std::to_string(enumeration.m_Variants.size()),
                             e->m_Span);
            return false;
        }
    }
    links_.IndexVariant(e->m_Text, e->m_Span, enumeration, variant->second);
    auto bits = make_expr();
    bits->m_Kind = Expr::Kind::Integer;
    bits->m_Literal = Expr::Literal::Number;
    bits->m_Text = bad ? "0" : std::to_string(uint64_t{1} << variant->second);
    bits->m_Span = e->m_Span;
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text.clear();
    e->m_FieldNames = {"bits"};
    e->m_FieldIndices.clear();
    e->m_Args.clear();
    e->m_Args.push_back(std::move(bits));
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
    const bool is_unary = e->m_Kind == Expr::Kind::Unary;
    // L-6 (D1045): `.a | .b` (or `E.a | E.b`) where a `Flags<E>` is expected: the left
    // variant literal is a one-bit set, so the operator is the set's (no hint: `.a` alone
    // has no type).
    const Type* flag_element = !is_unary && expected ? flags_element(*expected) : nullptr;
    bool flag_left =
        flag_element && e->m_Args[0]->m_Kind == Expr::Kind::Variant && e->m_Args[0]->m_Args.empty();
    auto left = flag_left ? std::optional<Type>(*expected) : hint(e->m_Args[0]);
    if (aborted()) {
        return false;
    }
    if (flag_element && left && *left == *flag_element) {
        flag_left = true; // `E.a | ..`: checked as the one-bit set too
        left = *expected;
    }
    // RF2.d.6 (Rhift F-031): `.a | .b | .c` = `(.a | .b) | .c`; the untyped left chain
    // checks as the expected set too (its own left variant then does).
    if (flag_element && !left && e->m_Args[0]->m_Kind == Expr::Kind::Binary) {
        flag_left = true;
        left = *expected;
    }
    // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
    // `receiver` re-borrows / copies it out of the reference.
    while (left && left->Reference()) {
        left = *left->m_Element;
    }
    // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
    // other operator) through `distinct_compare`; it never dispatches to std::ops.
    // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
    // instance turns a scalar receiver back into the built-in operator (instances.cpp).
    const bool parameter = left && left->m_Form == Type::Form::Parameter;
    // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
    // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
    if (!left && !is_unary &&
        (IsFloatingLiteral(e->m_Args[0]) ||
         (e->m_Args[0]->m_Kind == Expr::Kind::Integer && e->m_Args[0]->m_Literal == Expr::Literal::Number))) {
        left = Type{IsFloatingLiteral(e->m_Args[0]) ? "f64" : "i32"}; // an untyped literal
    }
    const std::string_view text = e->m_Text;
    const bool comparison = text == "==" || text == "!=" || text == "<" || text == "<=" ||
                            text == ">" || text == ">="; // Eq / Order take no Rhs
    const bool scalar_left =
        !is_unary && !comparison && left && !parameter && left->m_Form == Type::Form::Named &&
        (left->Numeric() || left->m_Name == "bool" || left->Character()) && [&] {
            auto right = hint(e->m_Args[1]);
            if (aborted()) {
                return false;
            }
            while (right && right->Reference()) {
                right = *right->m_Element;
            }
            return right && user_operand(*right) && !DistinctStructure(program, *right);
        }();
    if (aborted()) {
        return false;
    }
    const bool sv_eq = !is_unary && (text == "==" || text == "!=") && left &&
                       left->StringView() && program.LangInterface(LangItem::Eq) != nullptr;
    if (!left || (!parameter && !scalar_left && !sv_eq && !user_operand(*left)) ||
        DistinctStructure(program, *left) ||
        ((text == "==" || text == "!=") && BackedEnumeration(program, *left))) {
        return false;
    }
    const std::string op = e->m_Text;
    const auto entry = operator_interface_method(op, is_unary, true);
    if (!entry) {
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' cannot be overloaded (spec 11 Operators); " +
                             display_type(*left) + " has no built-in '" + op + "'",
                         e->m_Span);
        return false;
    }
    const auto [role, method] = *entry;
    const auto interface_name = LangItemSpec(role).Name();
    const Interface* interface = program.LangInterface(role);
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    if (parameter) {
        if (interface && SatisfiesInterface(program, *left, interface)) {
            Function* bm = bound_method(*left, std::string(method), e->m_Span);
            if (aborted()) {
                return false;
            }
            candidates.push_back(bm);
        }
    } else if (scalar_left) {
        candidates = statement_operator_methods(*left, interface, method, e->m_Args[0], e->m_Span);
        if (aborted()) {
            return false;
        }
    } else if (interface) {
        const bool conditional = program.m_ConformanceConditions.contains({interface, key});
        bool excluded = false;
        for (auto it = program.m_ConformanceMethods.lower_bound({interface, key, "", ""});
             it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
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
            fail_nonthrowing(s, "E0414", message, e->m_Span);
            return false;
        }
    }
    const std::string what = "ops::" + std::string(interface_name);
    if (candidates.empty()) {
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' needs " + display_type(*left) + " to implement " +
                             what + " (spec 11 Operators)",
                         e->m_Span);
        return false;
    }
    // Spec 11: concrete comparisons also require equality with Self (D732).
    const bool ordering = role == LangItem::Order;
    if (const Interface* eq = program.LangInterface(LangItem::Eq);
        ordering && eq && !SatisfiesBound(program, *left, eq, {})) {
        fail_nonthrowing(s, "E0102",
                         display_type(*left) +
                             " implements ops::Order but not ops::Eq; Order requires Eq"
                             " (spec 11 Operators)",
                         e->m_Span);
        return false;
    }
    Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
    if (!chosen) {
        // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
        // literal picks the only integer / floating right operand type.
        auto right = hint(e->m_Args[1]);
        if (aborted()) {
            return false;
        }
        while (right && right->Reference()) {
            right = *right->m_Element;
        }
        const bool floating = IsFloatingLiteral(e->m_Args[1]);
        const bool integral = !floating && e->m_Args[1]->m_Kind == Expr::Kind::Integer &&
                              e->m_Args[1]->m_Literal == Expr::Literal::Number;
        for (auto* f : candidates) {
            const Type& param = f->m_Parameters[1].m_Type;
            Type want = param.Reference() ? *param.m_Element : param;
            if (role == LangItem::Eq && TypeMentionsParameter(want)) {
                if (const auto* args = instance_parts(*left).second) {
                    want = substitute_type_params(program, f->m_Generics, *args, want);
                }
            }
            const bool fits = right      ? *right == want
                              : floating ? want.Floating()
                              : integral ? want.Integer()
                                         : false;
            if (fits) {
                if (chosen) {
                    std::string message = "operator '" + op;
                    message += "': the right operand fits several ";
                    message += what;
                    message += " conformances of ";
                    message += display_type(*left);
                    message += "; give it a type";
                    fail_nonthrowing(s, "E0102", message, e->m_Args[1]->m_Span);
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
                             e->m_Args[1]->m_Span);
            return false;
        }
    }
    if (e->m_Args[0]->m_Kind == Expr::Kind::PlaceValue && !left->Copyable()) {
        fail_nonthrowing(s, "E0102",
                         "compound assignment '" + op + "=' needs a copyable " +
                             display_type(*left) + " (spec 11 Operators); write `a = a " + op +
                             " b`",
                         e->m_Span);
        return false;
    }
    auto call = make_expr();
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = std::string(method);
    call->m_Span = e->m_Span;
    call->m_Args = std::move(e->m_Args);
    operator_methods[call.Get()] = chosen;
    if (flag_left) {
        flag_receivers[call.Get()] = *left;
    }
    invalidate_hint(e.Get());
    if (op == "!=") {
        e->m_Args.clear();
        e->m_Kind = Expr::Kind::Unary;
        e->m_Text = "!";
        e->m_Args.push_back(std::move(call));
    } else if (ordering) {
        // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
        e->m_Args.clear();
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Text = op == "<" ? "is_lt" : op == "<=" ? "is_le" : op == ">" ? "is_gt" : "is_ge";
        e->m_Args.push_back(std::move(call));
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
    const Interface* interface = program.LangInterface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.m_Form == Type::Form::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            Function* bm = bound_method(base, std::string(method), index->m_Span);
            if (aborted()) {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.m_ConformanceMethods.lower_bound({interface, key, "", ""});
             it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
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
    const Expr* operand = index.Get();
    const bool negated =
        operand->m_Kind == Expr::Kind::Unary && operand->m_Text == "-" && operand->m_Args.size() == 1;
    if (negated) {
        operand = operand->m_Args[0].Get();
    }
    const bool literal =
        !given && operand->m_Kind == Expr::Kind::Integer && operand->m_Literal == Expr::Literal::Number;
    Function* chosen = nullptr;
    Function* widened = nullptr;
    Function* integral = nullptr;
    for (auto* f : candidates) {
        const Type& want = f->m_Parameters[1].m_Type;
        if (given && *given == want) {
            chosen = f;
        }
        if (given && !widened && index_widens(*given, want)) {
            widened = f;
        }
        if (literal && want.Integer() && (!negated || want.SignedInt())) {
            if (want.m_Name == (negated ? "isize" : "usize")) {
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
                         "indexing: no ops::" + interface->m_Name + " conformance of " +
                             display_type(base) + " takes this index" +
                             (given ? " (" + display_type(*given) + ")" : std::string()),
                         index->m_Span);
        return nullptr;
    }
    return chosen;
}
bool Checker::index_operator(E& e, const std::optional<Type>& expected) {
    auto base = hint(e->m_Args[0]);
    if (aborted()) {
        return false;
    }
    if (!base && e->m_Args[0]->m_Kind != Expr::Kind::ArrayLiteral &&
        e->m_Args[0]->m_Kind != Expr::Kind::ArrayRepeat && e->m_Args[0]->m_Kind != Expr::Kind::Null) {
        {
            const bool prev_unsized = allow_unsized;
            allow_unsized = true;
            PlaceMark operand{place_operands, e->m_Args[0].Get()};
            expression(e->m_Args[0]);
            allow_unsized = prev_unsized;
        }
        if (aborted()) {
            return false;
        }
        e->m_Args[0]->m_Prechecked = true;
        base = e->m_Args[0]->m_Type;
    }
    Function* read = nullptr;
    for (size_t deref_steps = 0;; ++deref_steps) {
        while (base && (base->Reference() || base->m_Form == Type::Form::Owner)) {
            base = *base->m_Element;
        }
        if (!base || (base->m_Form != Type::Form::Parameter &&
                      (!user_operand(*base) || DistinctStructure(program, *base)))) {
            return false;
        }
        read = index_method(*base, LangItem::Index, "index", e->m_Args[1]);
        if (aborted()) {
            return false;
        }
        if (read) {
            break;
        }
        if (deref_steps >= max_deref_steps ||
            !lookup_deref_fn(*base, LangItem::Deref, "deref", e->m_Span)) {
            if (aborted()) {
                return false;
            }
            fail_nonthrowing(s, "E0102",
                             "indexing needs " + display_type(*base) +
                                 " to implement ops::Index (spec 11 Operators)",
                             e->m_Span);
            return false;
        }
        if (aborted()) {
            return false;
        }
        if (!e->m_Args[0]->m_Prechecked) {
            {
                const bool prev_unsized = allow_unsized;
                allow_unsized = true;
                PlaceMark operand{place_operands, e->m_Args[0].Get()};
                expression(e->m_Args[0]);
                allow_unsized = prev_unsized;
            }
            if (aborted()) {
                return false;
            }
            e->m_Args[0]->m_Prechecked = true;
        }
        if (!try_deref_step(e->m_Args[0], e->m_Span)) {
            return false;
        }
        e->m_Args[0]->m_Prechecked = true;
        base = e->m_Args[0]->m_Type;
    }
    Function* write = index_method(*base, LangItem::IndexMut, "index_mut", e->m_Args[1]);
    if (aborted()) {
        return false;
    }
    if (write && base->m_Form != Type::Form::Parameter && read->m_Result.m_Element &&
        write->m_Result.m_Element && *read->m_Result.m_Element != *write->m_Result.m_Element) {
        fail_nonthrowing(
            s, "E0102",
            display_type(*base) + ": the ops::IndexMut Output must be the ops::Index one",
            e->m_Span);
        return false;
    }
    auto call = make_expr();
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = "index";
    call->m_Span = e->m_Span;
    call->m_Args = std::move(e->m_Args);
    if (read->m_Parameters.size() == 2 && read->m_Parameters[1].m_Type == Type{"usize"}) {
        check_index_operand(call->m_Args[1]);
        if (aborted()) {
            return false;
        }
        call->m_Args[1]->m_Prechecked = true;
    }
    operator_methods[call.Get()] = read;
    // The Index node itself becomes the Dereference, so place marks on it stay valid.
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::Dereference;
    e->m_Args.push_back(std::move(call));
    index_places[e.Get()] = write;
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
    if ((place.m_Kind == Expr::Kind::Member || place.m_Kind == Expr::Kind::Index) && !place.m_Args.empty() &&
        place.m_Args[0] && !place.m_Args[0]->m_Type.Reference()) {
        if (!mutable_index(*place.m_Args[0])) {
            return false;
        }
        place.m_MutablePlace = place.m_Args[0]->m_MutablePlace;
        return true;
    }
    const auto found = index_places.find(&place);
    if (found == index_places.end() || place.m_MutablePlace || place.m_Args.empty()) {
        return false;
    }
    Function* write = found->second;
    Expr& call = *place.m_Args[0];
    const bool is_deref = call.m_Text == "deref";
    if (!write) {
        auto base = call.m_Args.empty() ? Type{} : call.m_Args[0]->m_Type;
        while (base.Reference()) {
            base = *base.m_Element;
        }
        fail_nonthrowing(s, "E0104",
                         is_deref ? ("this dereference needs mutable access: " + display_type(base) +
                                     " implements read-only deref without mutable deref")
                                  : ("this `a[i]` needs mutable access: " + display_type(base) +
                                     " implements ops::Index but not ops::IndexMut (spec 11 Operators)"),
                         place.m_Span);
        return false;
    }
    if (call.m_Args.empty() || call.m_Args[0]->m_Kind != Expr::Kind::Borrow || call.m_Args[0]->m_Args.empty()) {
        return false;
    }
    Expr& borrow = *call.m_Args[0];
    Expr& base = *borrow.m_Args[0];
    if (!base.m_MutablePlace && !mutable_index(base)) {
        return false;
    }
    if (!base.m_MutablePlace) {
        return false;
    }
    borrow.m_Text = "&mut";
    borrow.m_Type = Type::Compose(Type::Form::MutableReference, *borrow.m_Type.m_Element);
    call.m_Text = is_deref ? "deref_mut" : "index_mut";
    call.m_OperandsFirst = true;
    call.m_LinkName = write->m_LinkName;
    // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
    // count unlike index's is a checker bug: raise it instead of linking the generic body.
    if (call.m_InstanceCall && write->m_Generics.size() != call.m_InstanceCall->m_Args.size()) {
        std::fputs("internal error: index_mut type parameters differ from index\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (call.m_InstanceCall) {
        // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
        auto instance = std::make_shared<InstanceCall>(*call.m_InstanceCall);
        instance->m_Generic = write;
        bool concrete = true;
        for (const auto& argument : instance->m_Args) {
            concrete = concrete && !NeedsSubstitution(argument);
        }
        if (concrete) {
            call.m_LinkName = InstanceLinkName(write->m_LinkName, instance->m_Args);
        }
        call.m_InstanceCall = std::move(instance);
        {
            const EffectCaptureScope fx_scope(program);
            if (auto effect = fx_scope.Recorder()) {
                effect->FunctionArgs(SummaryEffect::WriteInstance, *write, call.m_InstanceCall->m_Args, concrete);
            }
        }
    }
    call.m_BoundInterface = write->m_BoundInterface;
    call.m_BoundArguments = write->m_BoundArguments;
    call.m_BorrowSource = write->m_BorrowSource;
    call.m_BorrowField = write->m_BorrowField;
    call.m_BorrowCarried = write->m_BorrowCarried;
    call.m_BorrowSourcesMore = write->m_BorrowSourcesMore;
    call.m_Type = Type::Compose(Type::Form::MutableReference, *call.m_Type.m_Element);
    operator_methods[&call] = write;
    place.m_MutablePlace = true;
    links_.RefreshDerefNotes(&call);
    return true;
}
Function* Checker::lookup_deref_fn(const Type& base, LangItem role, std::string_view method, Span span,
                          bool fail_ambiguous) {
    const Interface* interface = program.LangInterface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.m_Form == Type::Form::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            Function* bm = bound_method(base, std::string(method), span, nullptr, false);
            if (aborted()) {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.m_ConformanceMethods.lower_bound({interface, key, "", ""});
             it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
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
                         "ambiguous " + interface->m_Name + " conformance on " + display_type(base),
                         span);
        return nullptr;
    }
    return candidates.empty() ? nullptr : candidates[0];
}

bool Checker::try_raw_pointer_deref_step(E& expr, Span span, const std::string& context) {
    while (expr->m_Type.Reference() && expr->m_Type.m_Element && expr->m_Type.m_Element->Pointer()) {
        dereference_one(expr);
        if (aborted()) {
            return false;
        }
    }
    if (!expr->m_Type.Pointer() || !expr->m_Type.m_Element) {
        return false;
    }
    if (expr->m_Type.m_Element->m_Form == Type::Form::Named && expr->m_Type.m_Element->m_Name == "void") {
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
    if (const auto opaque = program.m_Structures->find(expr->m_Type.m_Element->m_Name);
        expr->m_Type.m_Element->m_Form == Type::Form::Named && opaque != program.m_Structures->end() &&
        opaque->second->m_COpaque) {
        fail_nonthrowing(s, "E0607",
                         "dereferencing needs a sized pointee; c opaque type '" +
                             opaque->second->m_Name + "' has no size or value",
                         span);
        return false;
    }
    auto deref = make_expr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = expr->m_Span;
    deref->m_Type = *expr->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = (expr->m_Type.m_Form == Type::Form::Pointer);
    deref->m_Args.push_back(std::move(expr));
    expr = std::move(deref);
    return true;
}

bool Checker::try_deref_step(E& receiver_expr, Span span) {
    Type base = receiver_expr->m_Type;
    while (base.Reference() || base.m_Form == Type::Form::Owner) {
        base = *base.m_Element;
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
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = "deref";
    call->m_Span = receiver_expr->m_Span;
    call->m_Args.push_back(std::move(receiver_expr));
    operator_methods[call.Get()] = read;
    links_.RecordSyntheticCall(call.Get());
    expression(call);
    if (aborted()) {
        return false;
    }
    if (!call->m_Type.Reference() || !call->m_Type.m_Element) {
        fail_nonthrowing(s, "E0102", "deref method must return a reference", span);
        return false;
    }
    if (write) {
        std::optional<Type> write_result;
        if (write->m_Generics.empty()) {
            write_result = write->m_Result;
        } else {
            write_result = method_hint(write, base);
            if (aborted()) {
                return false;
            }
        }
        const bool mismatched_generics =
            call->m_InstanceCall && write->m_Generics.size() != call->m_InstanceCall->m_Args.size();
        if (mismatched_generics ||
            (base.m_Form != Type::Form::Parameter &&
             (!write_result || write_result->m_Form != Type::Form::MutableReference ||
              !write_result->m_Element || *write_result->m_Element != *call->m_Type.m_Element))) {
            fail_nonthrowing(s, "E0102",
                             display_type(base) +
                                 ": the ops::DerefMut Target must match ops::Deref Target",
                             span);
            return false;
        }
    }
    const Expr* call_ptr = call.Get();
    auto deref = make_expr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = call->m_Span;
    deref->m_Type = *call->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = false;
    deref->m_Args.push_back(std::move(call));
    index_places[deref.Get()] = write;
    links_.RecordDeref(*deref, call_ptr, base);
    receiver_expr = std::move(deref);
    return true;
}

// Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
// right side first (Stmt::value_first).
bool Checker::through_index_mut(const Expr* place) {
    while (place && !place->m_Args.empty()) {
        if (place->m_Kind == Expr::Kind::Dereference && place->m_Args[0]->m_Kind == Expr::Kind::Call &&
            place->m_Args[0]->m_OperandsFirst) {
            return true;
        }
        if (place->m_Kind != Expr::Kind::Member && place->m_Kind != Expr::Kind::Index &&
            place->m_Kind != Expr::Kind::Dereference) {
            return false;
        }
        place = place->m_Args[0].Get();
    }
    return false;
}
// RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
// (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
// optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
// first would bind `T` to the payload and clash with the arguments.
bool Checker::returns_bare_parameter(const E& e) {
    if (e->m_Kind != Expr::Kind::Call || e->m_TypeArgs || e->m_Text.empty() || scopes.HasLocalRoot(e->m_Text)) {
        return false;
    }
    const auto fn_it = functions.find(e->m_Text);
    const auto* f = fn_it != functions.end() ? fn_it->second : nullptr;
    if (!f && e->m_Text.find('.') != std::string::npos) {
        f = find_function(e->m_Text, e->m_Span);
        if (aborted()) {
            return false;
        }
    }
    if (!f || f->m_Generics.empty() || f->m_Result.m_Form != Type::Form::Parameter ||
        !parameter_index(*f, f->m_Result)) {
        return false;
    }
    // Only when an argument already says `T` is an optional (`&mut s.item` with an optional
    // field); `replace(&mut map_value, move v)` with expected `V?` still wraps the `V`.
    for (size_t i = 0; i < f->m_Parameters.size() && i < e->m_Args.size(); ++i) {
        const auto& p = f->m_Parameters[i].m_Type;
        const bool direct = p.m_Form == Type::Form::Parameter && p.m_Name == f->m_Result.m_Name;
        const bool through = p.Reference() && p.m_Element && p.m_Element->m_Form == Type::Form::Parameter &&
                             p.m_Element->m_Name == f->m_Result.m_Name;
        if (!direct && !through) {
            continue;
        }
        auto argument = hint(e->m_Args[i]);
        if (aborted()) {
            return false;
        }
        if (argument && through && argument->Reference() && argument->m_Element) {
            argument = *argument->m_Element;
        } else if (through) {
            argument.reset();
        }
        if (argument) {
            return argument->m_Form == Type::Form::Optional;
        }
    }
    return false;
}

}  // namespace Agni
