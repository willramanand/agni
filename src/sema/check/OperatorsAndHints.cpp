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

namespace Agni
{

auto Checker::UserOperand(const Type& t) const -> bool
{
    // D780: the StringView lang item keeps its built-in text operators (`+` fold, slicing).
    // A scalar name is reserved (E0101), so it skips the two program-wide map lookups (P2 a2:
    // every `i32 + i32` paid them, a cache-missing walk that grows with the program).
    return t.m_Form == Type::Form::Named && !t.Bits() && !t.StringView() &&
           (m_Program.m_Structures->contains(t.m_Name) || m_Program.m_Enumerations->contains(t.m_Name));
}
// A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
// std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
// the conformances, the right operand's type picks among them. Returns false when the
// operator stays built in. `!=` = `!a.eq(&b)`.
// Search visible statement methods even when a private implementation was
// rejected before registration, so the call retains its E0111 diagnostic.
// Compare the resolved interface, including aliases and re-exports.
auto Checker::StatementOperatorMethods(const Type& left, const Interface* interface, std::string_view method,
                                       const E& operand, Span span) -> std::vector<Function*>
{
    if (!interface)
    {
        return {};
    }
    const bool k_Floating = IsFloatingLiteral(operand);
    const bool k_Integral =
        !k_Floating && operand->m_Kind == Expr::Kind::Integer && operand->m_Literal == Expr::Literal::Number;
    const auto& homes = ReexportHomes();
    std::vector<Function*> found;
    const auto* ci = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes)
    {
        const auto k_VisitFn = [&](Function& g)
        {
            // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
            const bool k_Fits =
                g.m_MethodType && (*g.m_MethodType == left || (k_Floating && g.m_MethodType->Floating()) ||
                                   (k_Integral && g.m_MethodType->Integer()));
            if (!g.m_ConformanceStatement || !k_Fits || g.m_Parameters.size() != 2)
            {
                return;
            }
            auto* owner = FindDeclaringUnit(m_Program, *home);
            const auto k_Implements = [&](size_t index)
            {
                if (!owner || index >= home->m_StatementRecords.size())
                {
                    return false;
                }
                const auto& written = home->m_StatementRecords[index].m_InterfaceType;
                return FindWrittenInterface(m_Program, *owner, written) == interface;
            };
            if ((k_Implements(*g.m_ConformanceStatement) || std::ranges::any_of(g.m_AlsoImplements, k_Implements)) &&
                std::ranges::find(found, &g) == found.end())
            {
                // As impl_method: a private statement method of another module is E0111,
                // a poisoned one silences the call (D201).
                if (home != &m_Module && !g.m_PublicSymbol)
                {
                    FailNonthrowing(m_S, "E0111", "method '" + g.m_Name + "' is private to module " + home->m_Name,
                                    span);
                    return;
                }
                NoteImportUse(home);
                if (Function* target = Usable(&g))
                {
                    found.push_back(target);
                }
            }
        };
        if (ci)
        {
            for (Function* g : ci->ImplementationsNamed(home, method))
            {
                if (DeclarationIndex::IsDeclaredFunction(*home, g))
                {
                    k_VisitFn(*g);
                    if (Aborted())
                    {
                        return {};
                    }
                }
            }
        }
        else
        {
            for (auto& g : home->m_Functions)
            {
                if (g.m_ConformanceStatement && std::string_view(g.m_Name).substr(g.m_Name.rfind('.') + 1) == method)
                {
                    k_VisitFn(g);
                    if (Aborted())
                    {
                        return {};
                    }
                }
            }
        }
    }
    return found;
}
// L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
auto Checker::FlagsElement(const Type& type) const -> const Type*
{
    if (type.m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Structures->find(type.m_Name);
    if (k_Found == m_Program.m_Structures->end())
    {
        return nullptr;
    }
    const Structure& structure = *k_Found->second;
    if (!m_Program.IsLangItem(LangItem::Flags, &structure) || structure.m_InstanceArgs.size() != 1)
    {
        return nullptr;
    }
    return &structure.m_InstanceArgs[0];
}
// L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
// a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
// order, at most 32 variants). The node becomes that initializer; false = not a flags use.
auto Checker::FlagLiteral(E& e, const Type& expected) -> bool
{
    const Type* element = FlagsElement(expected);
    if (!element)
    {
        return false;
    }
    const auto k_Variant = VariantNamed(e->m_Text, e->m_Span, *element, e.Get());
    if (Aborted() || !k_Variant || k_Variant->first->m_Type != *element)
    {
        return false; // not a variant of E: the ordinary path reports it
    }
    const Enumeration& enumeration = *k_Variant->first;
    // A bad element enum is reported once per enum (not per literal x variant); the
    // literal then becomes the empty set so no shift by >= 64 is ever computed.
    const auto k_Payload = std::ranges::find_if(enumeration.m_Variants,
                                                [](const auto& v)
                                                {
                                                    return !v.m_Fields.empty();
                                                });
    const bool k_Backed = enumeration.HasBackingInt();
    const bool k_TooMany = enumeration.m_Variants.size() > 32;
    const bool k_Bad = k_Backed || k_Payload != enumeration.m_Variants.end() || k_TooMany;
    if (k_Bad && m_FlagEnumsReported.insert(&enumeration).second)
    {
        if (k_Backed)
        {
            FailNonthrowing(m_S, "E0102",
                            "Flags<" + DisplayType(*element) + "> requires an unbacked fieldless enum; '" +
                                enumeration.m_Name + "' has explicit backing type '" +
                                DisplayType(*enumeration.m_ReprType) + "'",
                            e->m_Span);
            return false;
        }
        if (k_Payload != enumeration.m_Variants.end())
        {
            FailNonthrowing(m_S, "E0102",
                            "Flags<" + DisplayType(*element) + "> needs a fieldless enum; variant '" +
                                k_Payload->m_Name + "' has a payload",
                            e->m_Span);
            return false;
        }
        else
        {
            FailNonthrowing(m_S, "E0102",
                            "Flags<" + DisplayType(*element) + "> holds at most 32 variants; " + DisplayType(*element) +
                                " has " + std::to_string(enumeration.m_Variants.size()),
                            e->m_Span);
            return false;
        }
    }
    m_Links.IndexVariant(e->m_Text, e->m_Span, enumeration, k_Variant->second);
    auto bits = MakeExpr();
    bits->m_Kind = Expr::Kind::Integer;
    bits->m_Literal = Expr::Literal::Number;
    bits->m_Text = k_Bad ? "0" : std::to_string(uint64_t{1} << k_Variant->second);
    bits->m_Span = e->m_Span;
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text.clear();
    e->m_FieldNames = {"bits"};
    e->m_FieldIndices.clear();
    e->m_Args.clear();
    e->m_Args.push_back(std::move(bits));
    Expression(e, expected);
    return !Aborted();
}
auto Checker::OperatorInterfaceMethod(std::string_view op, bool isUnary, bool allowComparison)
    -> std::optional<std::pair<LangItem, std::string_view>>
{
    if (isUnary)
    {
        if (op == "-")
        {
            return std::pair<LangItem, std::string_view>{LangItem::Neg, "neg"};
        }
        if (op == "~")
        {
            return std::pair<LangItem, std::string_view>{LangItem::BitNot, "bitnot"};
        }
        return std::nullopt;
    }
    static constexpr std::array<std::pair<std::string_view, std::pair<LangItem, std::string_view>>, 16> k_Table{
        {{"+", {LangItem::Add, "add"}},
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
    const size_t k_Limit = allowComparison ? k_Table.size() : 10;
    for (size_t i = 0; i < k_Limit; ++i)
    {
        if (k_Table[i].first == op)
        {
            return k_Table[i].second;
        }
    }
    return std::nullopt;
}
auto Checker::OperatorCall(E& e, ExpectedType expected) -> bool
{
    const bool k_IsUnary = e->m_Kind == Expr::Kind::Unary;
    // L-6 (D1045): `.a | .b` (or `E.a | E.b`) where a `Flags<E>` is expected: the left
    // variant literal is a one-bit set, so the operator is the set's (no hint: `.a` alone
    // has no type).
    const Type* flagElement = !k_IsUnary && expected ? FlagsElement(*expected) : nullptr;
    bool flagLeft = flagElement && e->m_Args[0]->m_Kind == Expr::Kind::Variant && e->m_Args[0]->m_Args.empty();
    auto left = flagLeft                     ? std::optional<Type>(*expected)
                : e->m_Args[0]->m_Prechecked ? std::optional<Type>(e->m_Args[0]->m_Type)
                                             : Hint(e->m_Args[0]);
    if (Aborted())
    {
        return false;
    }
    if (flagElement && left && *left == *flagElement)
    {
        flagLeft = true; // `E.a | ..`: checked as the one-bit set too
        left = *expected;
    }
    // RF2.d.6 (Rhift F-031): `.a | .b | .c` = `(.a | .b) | .c`; the untyped left chain
    // checks as the expected set too (its own left variant then does).
    if (flagElement && !left && e->m_Args[0]->m_Kind == Expr::Kind::Binary)
    {
        flagLeft = true;
        left = *expected;
    }
    // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
    // `receiver` re-borrows / copies it out of the reference. Stop at shared `Slice<T>`
    // so `&Slice<T>` and `Slice<T>` dispatch on `Slice<T>` rather than bare `T[]`.
    while (left && left->Reference() && !(left->Slice() && left->m_Form == Type::Form::SharedReference))
    {
        left = *left->m_Element;
    }
    // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
    // other operator) through `distinct_compare`; it never dispatches to std::ops.
    // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
    // instance turns a scalar receiver back into the built-in operator (instances.cpp).
    const bool k_Parameter = left && left->m_Form == Type::Form::Parameter;
    // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
    // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
    if (!left && !k_IsUnary &&
        (IsFloatingLiteral(e->m_Args[0]) ||
         (e->m_Args[0]->m_Kind == Expr::Kind::Integer && e->m_Args[0]->m_Literal == Expr::Literal::Number)))
    {
        left = Type{IsFloatingLiteral(e->m_Args[0]) ? "f64" : "i32"}; // an untyped literal
    }
    const std::string_view k_Text = e->m_Text;
    const bool k_Comparison = k_Text == "==" || k_Text == "!=" || k_Text == "<" || k_Text == "<=" || k_Text == ">" ||
                              k_Text == ">="; // Eq / Order take no Rhs
    const bool k_ScalarLeft = !k_IsUnary && !k_Comparison && left && !k_Parameter &&
                              left->m_Form == Type::Form::Named &&
                              (left->Numeric() || left->m_Name == "bool" || left->Character()) && [&]
    {
        auto right = e->m_Args[1]->m_Prechecked ? std::optional<Type>(e->m_Args[1]->m_Type) : Hint(e->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        while (right && right->Reference() && !(right->Slice() && right->m_Form == Type::Form::SharedReference))
        {
            right = *right->m_Element;
        }
        return right && UserOperand(*right) && !DistinctStructure(m_Program, *right);
    }();
    if (Aborted())
    {
        return false;
    }
    const bool k_EqOp = !k_IsUnary && (k_Text == "==" || k_Text == "!=");
    const bool k_HasEq = k_EqOp && m_Program.LangInterface(LangItem::Eq) != nullptr;
    const auto k_HasUnboundParam = [&](this const auto& self, const Type& t) -> bool
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            bool active = false;
            EachNamedParameter(ActiveTypeParameters(m_Program), t.m_Name.Str(),
                               [&](const GenericParam&)
                               {
                                   active = true;
                               });
            return !active;
        }
        if (t.m_Element && self(*t.m_Element))
        {
            return true;
        }
        if (t.m_Error && self(*t.m_Error))
        {
            return true;
        }
        if (t.m_Params)
        {
            for (const auto& param : *t.m_Params)
            {
                if (self(param))
                {
                    return true;
                }
            }
        }
        if (t.m_Args)
        {
            for (const auto& arg : *t.m_Args)
            {
                if (self(arg.m_Type))
                {
                    return true;
                }
            }
        }
        return false;
    };
    if (k_EqOp && left && !e->m_Args[0]->m_Prechecked && !k_Parameter && k_HasUnboundParam(*left))
    {
        return false;
    }
    const bool k_SvEq = k_HasEq && left && left->StringView();
    const bool k_OptEq = k_HasEq && left && left->m_Form == Type::Form::Optional;
    const bool k_SliceEq = k_HasEq && left && left->Slice() && left->m_Form == Type::Form::SharedReference;
    // Leave mixed optional/non-optional equality (either operand order) for
    // ExpressionChecking's `k_FailOptionalCompare` diagnostic, and avoid hijacking
    // `opt == <unhinted>` (e.g. `opt == 5`) which would otherwise coerce into `Some(5)`.
    if (k_EqOp && left)
    {
        auto right = e->m_Args[1]->m_Prechecked ? std::optional<Type>(e->m_Args[1]->m_Type) : Hint(e->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        while (right && right->Reference() && !(right->Slice() && right->m_Form == Type::Form::SharedReference))
        {
            right = *right->m_Element;
        }
        const bool k_LeftOpt = left->m_Form == Type::Form::Optional;
        if (right && k_LeftOpt != (right->m_Form == Type::Form::Optional))
        {
            return false;
        }
        if (k_LeftOpt && !right && e->m_Args[1]->m_Kind != Expr::Kind::Null)
        {
            return false;
        }
    }
    if (!left || (!k_Parameter && !k_ScalarLeft && !k_SvEq && !k_OptEq && !k_SliceEq && !UserOperand(*left)) ||
        DistinctStructure(m_Program, *left) ||
        ((k_Text == "==" || k_Text == "!=") && BackedEnumeration(m_Program, *left)))
    {
        return false;
    }
    const std::string k_Op = e->m_Text;
    const auto k_Entry = OperatorInterfaceMethod(k_Op, k_IsUnary, true);
    if (!k_Entry)
    {
        FailNonthrowing(m_S, "E0102",
                        "operator '" + k_Op + "' cannot be overloaded (spec 11 Operators); " + DisplayType(*left) +
                            " has no built-in '" + k_Op + "'",
                        e->m_Span);
        return false;
    }
    const auto [k_Role, k_Method] = *k_Entry;
    const auto k_InterfaceName = LangItemSpec(k_Role).Name();
    const Interface* interface = m_Program.LangInterface(k_Role);
    const auto k_Key = ConformanceKey(m_Program, *left);
    std::vector<Function*> candidates;
    if (k_Parameter)
    {
        if (interface && SatisfiesInterface(m_Program, *left, interface))
        {
            Function* bm = BoundMethod(*left, std::string(k_Method), e->m_Span);
            if (Aborted())
            {
                return false;
            }
            candidates.push_back(bm);
        }
    }
    else if (k_ScalarLeft)
    {
        candidates = StatementOperatorMethods(*left, interface, k_Method, e->m_Args[0], e->m_Span);
        if (Aborted())
        {
            return false;
        }
    }
    else if (interface)
    {
        const bool k_Conditional = m_Program.m_ConformanceConditions.contains({interface, k_Key});
        bool excluded = false;
        for (auto it = m_Program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
             it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            if (std::get<3>(it->first) == k_Method)
            {
                if (k_Conditional && !SatisfiesInterface(m_Program, *left, interface, &std::get<2>(it->first)))
                {
                    excluded = true;
                    continue;
                }
                candidates.push_back(it->second.first);
            }
        }
        // R5c.1 slice 3 (D-C294): a conditional conformance answers only the instances
        // meeting its head.
        if (excluded && candidates.empty())
        {
            std::string message = "operator '";
            message += k_Op;
            message += "' needs ";
            message += DisplayType(*left);
            message += " to implement ops::";
            message += k_InterfaceName;
            message += "; its conformance holds only when the type arguments meet its bounds";
            FailNonthrowing(m_S, "E0414", message, e->m_Span);
            return false;
        }
    }
    const std::string k_What = "ops::" + std::string(k_InterfaceName);
    if (candidates.empty())
    {
        FailNonthrowing(m_S, "E0102",
                        "operator '" + k_Op + "' needs " + DisplayType(*left) + " to implement " + k_What +
                            " (spec 11 Operators)",
                        e->m_Span);
        return false;
    }
    // Spec 11: concrete comparisons also require equality with Self (D732).
    const bool k_Ordering = k_Role == LangItem::Order;
    if (const Interface* eq = m_Program.LangInterface(LangItem::Eq);
        k_Ordering && eq && !SatisfiesBound(m_Program, *left, eq, {}))
    {
        FailNonthrowing(m_S, "E0102",
                        DisplayType(*left) + " implements ops::Order but not ops::Eq; Order requires Eq"
                                             " (spec 11 Operators)",
                        e->m_Span);
        return false;
    }
    Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
    if (!chosen)
    {
        // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
        // literal picks the only integer / floating right operand type.
        auto right = e->m_Args[1]->m_Prechecked ? std::optional<Type>(e->m_Args[1]->m_Type) : Hint(e->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        while (right && right->Reference() && !(right->Slice() && right->m_Form == Type::Form::SharedReference))
        {
            right = *right->m_Element;
        }
        const bool k_Floating = IsFloatingLiteral(e->m_Args[1]);
        const bool k_Integral = !k_Floating && e->m_Args[1]->m_Kind == Expr::Kind::Integer &&
                                e->m_Args[1]->m_Literal == Expr::Literal::Number;
        for (auto* f : candidates)
        {
            const Type& param = f->m_Parameters[1].m_Type;
            Type want = (param.Reference() && !(param.Slice() && param.m_Form == Type::Form::SharedReference))
                            ? *param.m_Element
                            : param;
            if (k_Role == LangItem::Eq && TypeMentionsParameter(want))
            {
                if (const auto* args = InstanceParts(*left).second)
                {
                    want = SubstituteTypeParams(m_Program, f->m_Generics, *args, want);
                }
            }
            const bool k_Fits = right        ? *right == want
                                : k_Floating ? want.Floating()
                                : k_Integral ? want.Integer()
                                             : false;
            if (k_Fits)
            {
                if (chosen)
                {
                    std::string message = "operator '" + k_Op;
                    message += "': the right operand fits several ";
                    message += k_What;
                    message += " conformances of ";
                    message += DisplayType(*left);
                    message += "; give it a type";
                    FailNonthrowing(m_S, "E0102", message, e->m_Args[1]->m_Span);
                    return false;
                }
                chosen = f;
            }
        }
        if (!chosen)
        {
            FailNonthrowing(m_S, "E0102",
                            "operator '" + k_Op + "': no " + k_What + " conformance of " + DisplayType(*left) +
                                " takes this right operand" +
                                (right ? " (" + DisplayType(*right) + ")" : std::string()),
                            e->m_Args[1]->m_Span);
            return false;
        }
    }
    if (e->m_Args[0]->m_Kind == Expr::Kind::PlaceValue && !left->Copyable())
    {
        FailNonthrowing(m_S, "E0102",
                        "compound assignment '" + k_Op + "=' needs a copyable " + DisplayType(*left) +
                            " (spec 11 Operators); write `a = a " + k_Op + " b`",
                        e->m_Span);
        return false;
    }
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = std::string(k_Method);
    call->m_Span = e->m_Span;
    call->m_Args = std::move(e->m_Args);
    m_OperatorMethods[call->NodeId()] = chosen;
    if (flagLeft)
    {
        m_FlagReceivers[call->NodeId()] = *left;
    }
    InvalidateHint(e.Get());
    if (k_Op == "!=")
    {
        e->m_Args.clear();
        e->m_Kind = Expr::Kind::Unary;
        e->m_Text = "!";
        e->m_Args.push_back(std::move(call));
    }
    else if (k_Ordering)
    {
        // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
        e->m_Args.clear();
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Text = k_Op == "<" ? "is_lt" : k_Op == "<=" ? "is_le" : k_Op == ">" ? "is_gt" : "is_ge";
        e->m_Args.push_back(std::move(call));
    }
    else
    {
        e = std::move(call);
    }
    ExpressionValue(e, expected);
    return !Aborted();
}
auto Checker::IndexMethod(const Type& base, LangItem role, std::string_view method, const E& index) -> Function*
{
    const Interface* interface = m_Program.LangInterface(role);
    if (!interface)
    {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.m_Form == Type::Form::Parameter)
    {
        if (SatisfiesInterface(m_Program, base, interface))
        {
            Function* bm = BoundMethod(base, std::string(method), index->m_Span);
            if (Aborted())
            {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    }
    else
    {
        const auto k_Key = ConformanceKey(m_Program, base);
        for (auto it = m_Program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
             it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            if (std::get<3>(it->first) == method)
            {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() <= 1)
    {
        return candidates.empty() ? nullptr : candidates[0];
    }
    // `Index<usize>` + `Index<Key>`: the index operand's type picks; an untyped integer
    // literal picks `usize` (else the only integer Idx).
    auto given = Hint(index);
    if (Aborted())
    {
        return nullptr;
    }
    // `-1` is a unary minus over a literal: still a literal, and only a signed Idx takes it.
    const Expr* operand = index.Get();
    const bool k_Negated =
        operand->m_Kind == Expr::Kind::Unary && operand->m_Text == "-" && operand->m_Args.size() == 1;
    if (k_Negated)
    {
        operand = operand->m_Args[0].Get();
    }
    const bool k_Literal =
        !given && operand->m_Kind == Expr::Kind::Integer && operand->m_Literal == Expr::Literal::Number;
    Function* chosen = nullptr;
    Function* widened = nullptr;
    Function* integral = nullptr;
    for (auto* f : candidates)
    {
        const Type& want = f->m_Parameters[1].m_Type;
        if (given && *given == want)
        {
            chosen = f;
        }
        if (given && !widened && IndexWidens(*given, want))
        {
            widened = f;
        }
        if (k_Literal && want.Integer() && (!k_Negated || want.SignedInt()))
        {
            if (want.m_Name == (k_Negated ? "isize" : "usize"))
            {
                chosen = f;
            }
            integral = integral ? integral : f;
        }
    }
    if (!chosen && widened)
    {
        chosen = widened;
    }
    if (!chosen && k_Literal)
    {
        chosen = integral;
    }
    if (!chosen)
    {
        FailNonthrowing(m_S, "E0102",
                        "indexing: no ops::" + interface->m_Name + " conformance of " + DisplayType(base) +
                            " takes this index" + (given ? " (" + DisplayType(*given) + ")" : std::string()),
                        index->m_Span);
        return nullptr;
    }
    return chosen;
}
auto Checker::IndexOperator(E& e, const std::optional<Type>& expected) -> bool
{
    auto base = Hint(e->m_Args[0]);
    if (Aborted())
    {
        return false;
    }
    if (!base && e->m_Args[0]->m_Kind != Expr::Kind::ArrayLiteral && e->m_Args[0]->m_Kind != Expr::Kind::ArrayRepeat &&
        e->m_Args[0]->m_Kind != Expr::Kind::Null)
    {
        {
            const bool k_PrevUnsized = m_AllowUnsized;
            m_AllowUnsized = true;
            const PlaceMark k_Operand{m_PlaceOperands, e->m_Args[0].Get()};
            Expression(e->m_Args[0]);
            m_AllowUnsized = k_PrevUnsized;
        }
        if (Aborted())
        {
            return false;
        }
        e->m_Args[0]->m_Prechecked = true;
        base = e->m_Args[0]->m_Type;
    }
    Function* read = nullptr;
    for (size_t derefSteps = 0;; ++derefSteps)
    {
        while (base && (base->Reference() || base->m_Form == Type::Form::Owner))
        {
            base = *base->m_Element;
        }
        if (!base ||
            (base->m_Form != Type::Form::Parameter && (!UserOperand(*base) || DistinctStructure(m_Program, *base))))
        {
            return false;
        }
        read = IndexMethod(*base, LangItem::Index, "index", e->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        if (read)
        {
            break;
        }
        if (derefSteps >= k_MaxDerefSteps || !LookupDerefFn(*base, LangItem::Deref, "deref", e->m_Span))
        {
            if (Aborted())
            {
                return false;
            }
            FailNonthrowing(m_S, "E0102",
                            "indexing needs " + DisplayType(*base) + " to implement ops::Index (spec 11 Operators)",
                            e->m_Span);
            return false;
        }
        if (Aborted())
        {
            return false;
        }
        if (!e->m_Args[0]->m_Prechecked)
        {
            {
                const bool k_PrevUnsized = m_AllowUnsized;
                m_AllowUnsized = true;
                const PlaceMark k_Operand{m_PlaceOperands, e->m_Args[0].Get()};
                Expression(e->m_Args[0]);
                m_AllowUnsized = k_PrevUnsized;
            }
            if (Aborted())
            {
                return false;
            }
            e->m_Args[0]->m_Prechecked = true;
        }
        if (!TryDerefStep(e->m_Args[0], e->m_Span))
        {
            return false;
        }
        e->m_Args[0]->m_Prechecked = true;
        base = e->m_Args[0]->m_Type;
    }
    Function* write = IndexMethod(*base, LangItem::IndexMut, "index_mut", e->m_Args[1]);
    if (Aborted())
    {
        return false;
    }
    if (write && base->m_Form != Type::Form::Parameter && read->m_Result.m_Element && write->m_Result.m_Element &&
        *read->m_Result.m_Element != *write->m_Result.m_Element)
    {
        FailNonthrowing(m_S, "E0102", DisplayType(*base) + ": the ops::IndexMut Output must be the ops::Index one",
                        e->m_Span);
        return false;
    }
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = "index";
    call->m_Span = e->m_Span;
    call->m_Args = std::move(e->m_Args);
    if (read->m_Parameters.size() == 2 && read->m_Parameters[1].m_Type == Type{"usize"})
    {
        CheckIndexOperand(call->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        call->m_Args[1]->m_Prechecked = true;
    }
    m_OperatorMethods[call->NodeId()] = read;
    // The Index node itself becomes the Dereference, so place marks on it stay valid.
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::Dereference;
    e->m_Args.push_back(std::move(call));
    m_IndexPlaces[e->NodeId()] = write;
    ExpressionValue(e, expected);
    return !Aborted();
}
// A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
// `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
// False when there is none or the base is not mutable (the caller reports E0104).
auto Checker::MutableIndex(Expr& place) -> bool
{
    if ((place.m_Kind == Expr::Kind::Member || place.m_Kind == Expr::Kind::Index) && !place.m_Args.empty() &&
        place.m_Args[0] && !place.m_Args[0]->m_Type.Reference())
    {
        if (!MutableIndex(*place.m_Args[0]))
        {
            return false;
        }
        place.m_MutablePlace = place.m_Args[0]->m_MutablePlace;
        return true;
    }
    const auto k_Found = m_IndexPlaces.find(place.NodeId());
    if (k_Found == m_IndexPlaces.end() || place.m_MutablePlace || place.m_Args.empty())
    {
        return false;
    }
    Function* write = k_Found->second;
    Expr& call = *place.m_Args[0];
    const bool k_IsDeref = call.m_Text == "deref";
    if (!write)
    {
        auto base = call.m_Args.empty() ? Type{} : call.m_Args[0]->m_Type;
        while (base.Reference())
        {
            base = *base.m_Element;
        }
        FailNonthrowing(m_S, "E0104",
                        k_IsDeref ? ("this dereference needs mutable access: " + DisplayType(base) +
                                     " implements read-only deref without mutable deref")
                                  : ("this `a[i]` needs mutable access: " + DisplayType(base) +
                                     " implements ops::Index but not ops::IndexMut (spec 11 Operators)"),
                        place.m_Span);
        return false;
    }
    if (call.m_Args.empty() || call.m_Args[0]->m_Kind != Expr::Kind::Borrow || call.m_Args[0]->m_Args.empty())
    {
        return false;
    }
    Expr& borrow = *call.m_Args[0];
    Expr& base = *borrow.m_Args[0];
    if (!base.m_MutablePlace && !MutableIndex(base))
    {
        return false;
    }
    if (!base.m_MutablePlace)
    {
        return false;
    }
    borrow.m_Text = "&mut";
    borrow.m_Type = Type::Compose(Type::Form::MutableReference, *borrow.m_Type.m_Element);
    call.m_Text = k_IsDeref ? "deref_mut" : "index_mut";
    call.m_OperandsFirst = true;
    call.m_LinkName = write->m_LinkName;
    // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
    // count unlike index's is a checker bug: raise it instead of linking the generic body.
    if (call.m_InstanceCall && write->m_Generics.size() != call.m_InstanceCall->m_Args.size())
    {
        std::fputs("internal error: index_mut type parameters differ from index\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (call.m_InstanceCall)
    {
        // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
        auto instance = std::make_shared<InstanceCall>(*call.m_InstanceCall);
        instance->m_Generic = write;
        bool concrete = true;
        for (const auto& argument : instance->m_Args)
        {
            concrete = concrete && !NeedsSubstitution(argument);
        }
        if (concrete)
        {
            call.m_LinkName = InstanceLinkName(write->m_LinkName, instance->m_Args);
        }
        call.m_InstanceCall = std::move(instance);
        {
            const EffectCaptureScope k_FxScope(m_Program);
            if (auto effect = k_FxScope.Recorder())
            {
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
    m_OperatorMethods[call.NodeId()] = write;
    place.m_MutablePlace = true;
    m_Links.RefreshDerefNotes(&call);
    return true;
}
auto Checker::LookupDerefFn(const Type& base, LangItem role, std::string_view method, Span span, bool failAmbiguous)
    -> Function*
{
    const Interface* interface = m_Program.LangInterface(role);
    if (!interface)
    {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.m_Form == Type::Form::Parameter)
    {
        if (SatisfiesInterface(m_Program, base, interface))
        {
            Function* bm = BoundMethod(base, std::string(method), span, nullptr, false);
            if (Aborted())
            {
                return nullptr;
            }
            candidates.push_back(bm);
        }
    }
    else
    {
        const auto k_Key = ConformanceKey(m_Program, base);
        for (auto it = m_Program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
             it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            if (std::get<3>(it->first) == method && it->second.first)
            {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() > 1)
    {
        if (!failAmbiguous)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0416", "ambiguous " + interface->m_Name + " conformance on " + DisplayType(base), span);
        return nullptr;
    }
    return candidates.empty() ? nullptr : candidates[0];
}

auto Checker::TryRawPointerDerefStep(E& expr, Span span, const std::string& context) -> bool
{
    while (expr->m_Type.Reference() && expr->m_Type.m_Element && expr->m_Type.m_Element->Pointer())
    {
        DereferenceOne(expr);
        if (Aborted())
        {
            return false;
        }
    }
    if (!expr->m_Type.Pointer() || !expr->m_Type.m_Element)
    {
        return false;
    }
    if (expr->m_Type.m_Element->m_Form == Type::Form::Named && expr->m_Type.m_Element->m_Name == "void")
    {
        return false;
    }
    if (m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, span,
                            "dereferencing a raw pointer for " + context +
                                " requires an `unsafe { }` block (the pointer must be valid, aligned and "
                                "point to a live value)",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return false;
    }
    if (const auto k_Opaque = m_Program.m_Structures->find(expr->m_Type.m_Element->m_Name);
        expr->m_Type.m_Element->m_Form == Type::Form::Named && k_Opaque != m_Program.m_Structures->end() &&
        k_Opaque->second->m_COpaque)
    {
        FailNonthrowing(m_S, "E0607",
                        "dereferencing needs a sized pointee; c opaque type '" + k_Opaque->second->m_Name +
                            "' has no size or value",
                        span);
        return false;
    }
    auto deref = MakeExpr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = expr->m_Span;
    deref->m_Type = *expr->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = (expr->m_Type.m_Form == Type::Form::Pointer);
    deref->m_Args.push_back(std::move(expr));
    expr = std::move(deref);
    return true;
}

auto Checker::TryDerefStep(E& receiverExpr, Span span) -> bool
{
    Type base = receiverExpr->m_Type;
    while (base.Reference() || base.m_Form == Type::Form::Owner)
    {
        base = *base.m_Element;
    }
    Function* read = LookupDerefFn(base, LangItem::Deref, "deref", span);
    if (Aborted() || !read)
    {
        return false;
    }
    Function* write = LookupDerefFn(base, LangItem::DerefMut, "deref_mut", span);
    if (Aborted())
    {
        return false;
    }
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::MethodCall;
    call->m_Text = "deref";
    call->m_Span = receiverExpr->m_Span;
    receiverExpr->m_Prechecked = true;
    call->m_Args.push_back(std::move(receiverExpr));
    m_OperatorMethods[call->NodeId()] = read;
    m_Links.RecordSyntheticCall(call.Get());
    Expression(call);
    if (Aborted())
    {
        return false;
    }
    if (!call->m_Type.Reference() || !call->m_Type.m_Element)
    {
        FailNonthrowing(m_S, "E0102", "deref method must return a reference", span);
        return false;
    }
    if (write)
    {
        std::optional<Type> writeResult;
        if (write->m_Generics.empty())
        {
            writeResult = write->m_Result;
        }
        else
        {
            writeResult = MethodHint(write, base);
            if (Aborted())
            {
                return false;
            }
        }
        const bool k_MismatchedGenerics =
            call->m_InstanceCall && write->m_Generics.size() != call->m_InstanceCall->m_Args.size();
        if (k_MismatchedGenerics || (base.m_Form != Type::Form::Parameter &&
                                     (!writeResult || writeResult->m_Form != Type::Form::MutableReference ||
                                      !writeResult->m_Element || *writeResult->m_Element != *call->m_Type.m_Element)))
        {
            FailNonthrowing(m_S, "E0102", DisplayType(base) + ": the ops::DerefMut Target must match ops::Deref Target",
                            span);
            return false;
        }
    }
    const Expr* callPtr = call.Get();
    auto deref = MakeExpr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = call->m_Span;
    deref->m_Type = *call->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = false;
    deref->m_Args.push_back(std::move(call));
    m_IndexPlaces[deref->NodeId()] = write;
    m_Links.RecordDeref(*deref, callPtr, base);
    receiverExpr = std::move(deref);
    return true;
}

// Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
// right side first (Stmt::value_first).
auto Checker::ThroughIndexMut(const Expr* place) -> bool
{
    while (place && !place->m_Args.empty())
    {
        if (place->m_Kind == Expr::Kind::Dereference && place->m_Args[0]->m_Kind == Expr::Kind::Call &&
            place->m_Args[0]->m_OperandsFirst)
        {
            return true;
        }
        if (place->m_Kind != Expr::Kind::Member && place->m_Kind != Expr::Kind::Index &&
            place->m_Kind != Expr::Kind::Dereference)
        {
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
auto Checker::ReturnsBareParameter(const E& e) -> bool
{
    if (e->m_Kind != Expr::Kind::Call || e->m_TypeArgs || e->m_Text.empty() || m_Scopes.HasLocalRoot(e->m_Text))
    {
        return false;
    }
    const auto k_FnIt = m_Functions.find(e->m_Text);
    const auto* f = k_FnIt != m_Functions.end() ? k_FnIt->second : nullptr;
    if (!f && e->m_Text.find('.') != std::string::npos)
    {
        f = FindFunction(e->m_Text, e->m_Span);
        if (Aborted())
        {
            return false;
        }
    }
    if (!f || f->m_Generics.empty() || f->m_Result.m_Form != Type::Form::Parameter || !ParameterIndex(*f, f->m_Result))
    {
        return false;
    }
    // Only when an argument already says `T` is an optional (`&mut s.item` with an optional
    // field); `replace(&mut map_value, move v)` with expected `V?` still wraps the `V`.
    for (size_t i = 0; i < f->m_Parameters.size() && i < e->m_Args.size(); ++i)
    {
        const auto& p = f->m_Parameters[i].m_Type;
        const bool k_Direct = p.m_Form == Type::Form::Parameter && p.m_Name == f->m_Result.m_Name;
        const bool k_Through = p.Reference() && p.m_Element && p.m_Element->m_Form == Type::Form::Parameter &&
                               p.m_Element->m_Name == f->m_Result.m_Name;
        if (!k_Direct && !k_Through)
        {
            continue;
        }
        auto argument = Hint(e->m_Args[i]);
        if (Aborted())
        {
            return false;
        }
        if (argument && k_Through && argument->Reference() && argument->m_Element)
        {
            argument = *argument->m_Element;
        }
        else if (k_Through)
        {
            argument.reset();
        }
        if (argument)
        {
            return argument->m_Form == Type::Form::Optional;
        }
    }
    return false;
}

} // namespace Agni
