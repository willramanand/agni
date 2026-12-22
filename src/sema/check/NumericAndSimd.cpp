#include "sema/CheckerInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
void RecordRuleFailure(Checker& checker, Source& source, DiagnosticRules::Rule rule, Span span, std::string message,
                       std::string operation, std::string note, std::string place = {},
                       std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
{
    auto diagnostic =
        DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (diagnostic.m_Facts)
    {
        auto& facts = *diagnostic.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
            {
                facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
            }
        }
    }
    checker.RecordStop(source, std::move(diagnostic));
}
} // namespace

// `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
// name: {T, the member}, else nothing.
auto Checker::IntStatic(const Expr& e) const -> std::optional<std::pair<Type, std::string>>
{
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call =
        e.m_Kind == Expr::Kind::Call &&
        (k_Beta ? (e.m_TypeLevelPath ? e.m_ModuleSegments == 1 : e.m_ModuleSegments == 0) : e.m_ModuleSegments == 0);
    if (!k_Call || e.m_TypeArgs || e.m_OwnerTypeArgs || m_Scopes.HasLocalRoot(e.m_Text))
    {
        return std::nullopt;
    }
    const auto k_Dot = e.m_Text.find('.');
    if (k_Dot == std::string::npos || e.m_Text.find('.', k_Dot + 1) != std::string::npos)
    {
        return std::nullopt;
    }
    const Type k_T{e.m_Text.substr(0, k_Dot)};
    std::string member = e.m_Text.substr(k_Dot + 1);
    if (!k_T.Integer() || (member != "from_be" && member != "from_le" && member != "from_le_bytes" &&
                           member != "from_be_bytes" && member != "from_ne_bytes"))
    {
        return std::nullopt;
    }
    return std::pair{k_T, std::move(member)};
}
// A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
// the method (its constant receiver folds); false leaves `e` untouched.
auto Checker::IntConstantCall(E& e) -> bool
{
    const auto k_Dot = e->m_Text.find_last_of('.');
    const IntegerMethod* info = nullptr;
    if (e->m_Kind == Expr::Kind::Call && k_Dot != std::string::npos && !e->m_TypeArgs && !e->m_OwnerTypeArgs)
    {
        info = FindIntegerMethod(std::string_view(e->m_Text).substr(k_Dot + 1));
        if (!info)
        {
            return false;
        }
        auto object = MakeExpr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e->m_Text.substr(0, k_Dot);
        object->m_ModuleSegments = e->m_ModuleSegments;
        object->m_TypeLevelPath = e->m_TypeLevelPath;
        object->m_Span = e->m_Span;
        const auto k_SelfHint = HintUncached(object);
        if (Aborted())
        {
            return true;
        }
        if (!k_SelfHint || !IsIntegerReceiver(*k_SelfHint))
        {
            return false;
        }
        info->RegisterHint(*k_SelfHint);
        InvalidateHint(e.Get());
        e->m_ModuleSegments = 0;
        e->m_TypeLevelPath = false;
        e->m_Text = e->m_Text.substr(k_Dot + 1);
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Args.insert(e->m_Args.begin(), std::move(object));
    }
    return e->m_Kind == Expr::Kind::MethodCall && IntMethod(e, info);
}
// `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
// false when `e` is neither.
// H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
// methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::Kind::PointerMethod
// "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
// integer type T); a constant operand folds here, so constants and run time agree.
auto Checker::IntMethod(E& e, const IntegerMethod* info) -> bool
{
    Type t;
    std::string op;
    if (auto found = IntStatic(*e))
    {
        t = found->first;
        op = std::move(found->second);
        if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127",
                            e->m_Text + " takes one " + DisplayType(op.ends_with("_bytes") ? IntegerBytesType(t) : t) +
                                " value",
                            e->m_Span);
            return true;
        }
        Expression(e->m_Args[0], op.ends_with("_bytes") ? IntegerBytesType(t) : t);
        if (Aborted())
        {
            return true;
        }
        if (op == "from_be" || op == "from_le")
        {
            Dereference(e->m_Args[0]);
            if (Aborted())
            {
                return true;
            }
        }
    }
    else if (e->m_Kind == Expr::Kind::MethodCall && !e->m_Args.empty())
    {
        const auto k_SelfHint = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return true;
        }
        if (!k_SelfHint || !IsIntegerReceiver(*k_SelfHint))
        {
            return false;
        }
        if (!info)
        {
            info = FindIntegerMethod(e->m_Text);
            if (!info)
            {
                return false;
            }
        }
        info->RegisterHint(*k_SelfHint);
        op = e->m_Text;
        if (e->m_TypeArgs)
        {
            FailNonthrowing(m_S, "E0127", "'" + op + "' is not generic; drop the type arguments", e->m_Span);
            return true;
        }
        if (e->m_Args.size() != (info->m_Count ? 2u : 1u))
        {
            FailNonthrowing(m_S, "E0127", op + (info->m_Count ? " takes one u32 argument" : " takes no arguments"),
                            e->m_Span);
            return true;
        }
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return true;
        }
        Dereference(e->m_Args[0]);
        if (Aborted())
        {
            return true;
        }
        t = e->m_Args[0]->m_Type;
        if (info->m_UnsignedOnly && t.SignedInt())
        {
            FailNonthrowing(m_S, "E0102",
                            op + " needs an unsigned integer; `" + DisplayType(t) +
                                "` is signed (cast to the unsigned type of the same width)",
                            e->m_Span);
            return true;
        }
        if (info->m_Count)
        {
            Expression(e->m_Args[1], Type{"u32"});
            if (Aborted())
            {
                return true;
            }
            Dereference(e->m_Args[1]);
            if (Aborted())
            {
                return true;
            }
        }
    }
    else
    {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = info ? info->ResultType(t) : t;
    e->m_CastType = t;
    e->m_IsPlace = false;
    e->m_Text = "int." + op;
    if (e->m_Type.Integer() || e->m_Type.m_Name == "bool")
    {
        const auto& arg = e->m_Args[0];
        const bool k_Counted = e->m_Args.size() == 2;
        if (arg->m_Constant && (!k_Counted || e->m_Args[1]->m_Constant))
        {
            const auto k_Folded = FoldIntegerMethod(m_Program, m_S, op, *arg->m_Constant,
                                                    k_Counted ? *e->m_Args[1]->m_Constant : Wide{0}, t, e->m_Span);
            if (Aborted())
            {
                return true;
            }
            if (k_Folded)
            {
                e->m_Constant = *k_Folded;
            }
        }
        else if (op.ends_with("_bytes") && op.starts_with("from_") && arg->m_Kind == Expr::Kind::ArrayLiteral)
        {
            if (const auto k_Folded = FoldIntegerBytes(op, *arg, t))
            {
                e->m_Constant = *k_Folded;
            }
        }
    }
    return true;
}
// H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
// `x.op(..)` becomes Expr::Kind::PointerMethod "float.<op>" (args = the receiver + its operands,
// cast_type = the float type). Transcendentals call the correctly-rounded agni_math_*
// runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
auto Checker::FloatMethodType(Type receiver, const FloatMethod& method, Span span) -> Type
{
    while (receiver.Reference())
    {
        receiver = *receiver.m_Element;
    }
    if (method.m_ReturnsPair)
    {
        return m_Program.m_Navigating ? Type::Tuple({receiver, receiver})
                                      : MakeTuple(m_Program, &m_Unit, {receiver, receiver}, span);
    }
    return receiver;
}
// `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
auto Checker::CheckFloatMethod(E& e) -> bool
{
    if (e->m_Kind != Expr::Kind::MethodCall || e->m_Args.empty())
    {
        return false;
    }
    const auto k_SelfHint = Hint(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    if (!k_SelfHint)
    {
        return false;
    }
    const auto* method = FindFloatMethod(*k_SelfHint, e->m_Text);
    if (!method)
    {
        return false;
    }
    // Register the inferred pair before argument checking, including on failures.
    if (method->m_ReturnsPair)
    {
        FloatMethodType(*k_SelfHint, *method);
        if (Aborted())
        {
            return true;
        }
    }
    const std::string k_Op = e->m_Text;
    using FloatArgs = FloatMethod::Args;
    const FloatArgs k_Args = method->m_Args;
    if (e->m_TypeArgs)
    {
        FailNonthrowing(m_S, "E0127", "'" + k_Op + "' is not generic; drop the type arguments", e->m_Span);
        return true;
    }
    Expression(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    Dereference(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    const Type k_T = e->m_Args[0]->m_Type;
    const size_t k_Count = k_Args == FloatArgs::None ? 0 : k_Args == FloatArgs::SameTwo ? 2 : 1;
    const Type k_Operand = k_Args == FloatArgs::I32 ? Type{"i32"} : k_T;
    if (e->m_Args.size() != k_Count + 1)
    {
        FailNonthrowing(m_S, "E0127",
                        k_Op + (k_Count == 0   ? std::string(" takes no arguments")
                                : k_Count == 1 ? " takes one " + DisplayType(k_Operand) + " argument"
                                               : " takes two " + DisplayType(k_Operand) + " arguments"),
                        e->m_Span);
        return true;
    }
    for (size_t i = 1; i <= k_Count; ++i)
    {
        Expression(e->m_Args[i], k_Operand);
        if (Aborted())
        {
            return true;
        }
        Dereference(e->m_Args[i]);
        if (Aborted())
        {
            return true;
        }
        if (!(e->m_Args[i]->m_Type == k_Operand))
        {
            FailNonthrowing(m_S, "E0102",
                            k_Op + " expects " + DisplayType(k_Operand) + ", found " +
                                DisplayType(e->m_Args[i]->m_Type),
                            e->m_Args[i]->m_Span);
            return true;
        }
    }
    // so-0 (h7-7f nit): constant bounds that always panic P0011 (lo > hi or a NaN bound) are
    // E0501, like the other constant forms of a runtime panic.
    if (k_Op == "clamp" && e->m_Args.size() == 3)
    {
        const auto& lo = e->m_Args[1]->m_FloatingConstant;
        const auto& hi = e->m_Args[2]->m_FloatingConstant;
        if (lo && hi && !(*lo <= *hi))
        {
            FailNonthrowing(m_S, "E0501",
                            "clamp bounds are constant and always panic P0011: needs lo <= hi, neither NaN", e->m_Span);
            return true;
        }
    }
    const Type k_ResultType = FloatMethodType(k_T, *method, e->m_Span);
    if (Aborted())
    {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = k_ResultType;
    e->m_CastType = k_T;
    e->m_IsPlace = false;
    e->m_Text = "float." + k_Op;
    return true;
}
// H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
// `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
void Checker::SimdBinary(E& e, bool logical, bool compare, bool shift)
{
    const auto& op = e->m_Text;
    const Type k_T = e->m_Args[0]->m_Type;
    if (logical || compare)
    {
        FailNonthrowing(m_S, "E0102",
                        "Simd values have no '" + op +
                            "'; compare lanes with lanes_eq / lanes_ne / lanes_lt / lanes_le / "
                            "lanes_gt / lanes_ge (a lane mask)",
                        e->m_Span);
        return;
    }
    // H7.7f (D909 overruled, D928): one operand may be a scalar of the lane type exactly
    // (no implicit conversion); it becomes `simd.splat(x)`, so lowering sees two vectors.
    // A shift count may be a scalar; a shifted scalar may not.
    const Type& right = e->m_Args[1]->m_Type;
    const size_t k_Scalar = !k_T.Simd() ? 0 : !right.Simd() ? 1 : 2;
    const Type k_Vector = k_Scalar == 0 ? right : k_T;
    if (k_Scalar == 2
            ? !(right == k_T)
            : !k_Vector.Simd() || !(e->m_Args[k_Scalar]->m_Type == *k_Vector.m_Element) || (shift && k_Scalar == 0))
    {
        const std::string k_Found = "found `" + DisplayType(k_T) + "` and `" + DisplayType(right) + "`";
        if (k_Scalar != 2 && k_Vector.Simd() && (!shift || k_Scalar != 0))
        {
            FailNonthrowing(m_S, "E0102",
                            "operator '" + op + "' broadcasts a scalar of the lane type `" +
                                DisplayType(*k_Vector.m_Element) + "` only (no implicit conversion); " + k_Found,
                            e->m_Args[k_Scalar]->m_Span);
            return;
        }
        FailNonthrowing(m_S, "E0102",
                        "operator '" + op + "' needs two values of one Simd type" +
                            (shift ? std::string(" or a lane-type scalar shift count")
                                   : std::string(" or a Simd and a lane-type scalar")) +
                            "; " + k_Found,
                        e->m_Span);
        return;
    }
    if (k_Scalar != 2)
    {
        auto splat = MakeExpr();
        splat->m_Kind = Expr::Kind::PointerMethod;
        splat->m_Text = "simd.splat";
        splat->m_Span = e->m_Args[k_Scalar]->m_Span;
        splat->m_Type = k_Vector;
        splat->m_CastType = k_Vector;
        splat->m_IsPlace = false;
        splat->m_Args.push_back(std::move(e->m_Args[k_Scalar]));
        e->m_Args[k_Scalar] = std::move(splat);
    }
    const Type& lane = *k_Vector.m_Element;
    const bool k_Wrapping = op == "+%" || op == "-%" || op == "*%";
    if (lane.Floating() ? op != "+" && op != "-" && op != "*" && op != "/"
                        : !(k_Wrapping || shift || op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
                            op == "&" || op == "|" || op == "^"))
    {
        FailNonthrowing(m_S, "E0102", "operator '" + op + "' does not apply to `" + DisplayType(k_Vector) + "` lanes",
                        e->m_Span);
        return;
    }
    e->m_Type = k_Vector;
}
// H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
// compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
// `TxN` alias) become Expr::Kind::PointerMethod "simd.<op>" (args = the receiver first, then the
// arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
// never a constant (lowering builds it per lane, also at O0).
auto Checker::SimdReceiver(Type receiver) -> Type
{
    while (receiver.Reference())
    {
        receiver = *receiver.m_Element;
    }
    return receiver;
}
// `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
// member}, else nothing.
auto Checker::SimdStatic(const Expr& e) const -> std::optional<std::pair<Type, std::string>>
{
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call =
        e.m_Kind == Expr::Kind::Call &&
        (k_Beta ? (e.m_TypeLevelPath ? e.m_ModuleSegments == 1 : e.m_ModuleSegments == 0) : e.m_ModuleSegments == 0);
    if (!k_Call || e.m_TypeArgs || e.m_OwnerTypeArgs || m_Scopes.HasLocalRoot(e.m_Text))
    {
        return std::nullopt;
    }
    const auto k_Dot = e.m_Text.find('.');
    if (k_Dot == std::string::npos || e.m_Text.find('.', k_Dot + 1) != std::string::npos)
    {
        return std::nullopt;
    }
    const auto k_Root = e.m_Text.substr(0, k_Dot);
    std::string member = e.m_Text.substr(k_Dot + 1);
    if (member != "splat" && member != "from_array" && member != "load")
    {
        return std::nullopt;
    }
    if (const auto k_Alias = SimdAlias(k_Root); k_Alias && !ShadowsSimd(m_Program, m_Unit, k_Root))
    {
        return std::pair{Type::SimdOf(CanonicalType(k_Alias->first), k_Alias->second), std::move(member)};
    }
    // `type V3 = Simd<f32, 3>;` names a Simd of any lane count (spec SIMD rule 1): the only
    // spelling with static members when N is not a `TxN` name.
    if (const auto k_Named = FindVisibleAlias(m_Program, m_Unit, k_Root);
        k_Named && k_Named->m_Alias.m_Generics.empty() && k_Named->m_Alias.m_Resolved &&
        k_Named->m_Alias.m_Resolved->Simd())
    {
        return std::pair{*k_Named->m_Alias.m_Resolved, std::move(member)};
    }
    return std::nullopt;
}
void Checker::SimdArity(const E& e, size_t count, const std::string& what)
{
    if (e->m_Args.size() != count + 1)
    {
        FailNonthrowing(m_S, "E0127", e->m_Text + " takes " + what, e->m_Span);
        return;
    }
}
void Checker::SimdLanesNeed(const E& e, const Type& t, bool ok, const std::string& what)
{
    if (!ok)
    {
        FailNonthrowing(m_S, "E0102",
                        e->m_Text + " needs " + what + " lanes; `" + DisplayType(t) + "` has " +
                            DisplayType(*t.m_Element) + " lanes",
                        e->m_Span);
        return;
    }
}
// `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
// false when `e` is neither.
auto Checker::SimdMethod(E& e) -> bool
{
    Type t;
    std::string op;
    if (auto found = SimdStatic(*e))
    {
        t = found->first;
        op = std::move(found->second);
        if (op == "load")
        {
            // Bounds-checked unaligned load of lanes xs[i .. i + N] (P0006).
            if (e->m_Args.size() != 2)
            {
                FailNonthrowing(m_S, "E0127",
                                e->m_Text + " takes a " + DisplayType(SimdView(t, false)) + " and a usize index",
                                e->m_Span);
                return true;
            }
            Expression(e->m_Args[0], SimdView(t, false));
            if (Aborted())
            {
                return true;
            }
            Expression(e->m_Args[1], Type{"usize"});
            if (Aborted())
            {
                return true;
            }
            Dereference(e->m_Args[1]);
            if (Aborted())
            {
                return true;
            }
        }
        else if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127",
                            e->m_Text + " takes one " +
                                DisplayType(op == "splat" ? *t.m_Element : Type::Array(*t.m_Element, t.m_Length)) +
                                " value",
                            e->m_Span);
            return true;
        }
        if (op != "load")
        {
            Expression(e->m_Args[0], op == "splat" ? *t.m_Element : Type::Array(*t.m_Element, t.m_Length));
            if (Aborted())
            {
                return true;
            }
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Type = t;
        e->m_CastType = t;
        e->m_IsPlace = false;
        e->m_Text = "simd." + op;
        return true;
    }
    if (e->m_Kind != Expr::Kind::MethodCall || e->m_Args.empty())
    {
        return false;
    }
    const auto k_SelfHint = Hint(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    if (!k_SelfHint)
    {
        return false;
    }
    const auto* method = FindSimdMethod(*k_SelfHint, e->m_Text);
    if (!method)
    {
        return false;
    }
    method->RegisterHint(*k_SelfHint);
    op = e->m_Text;
    if (e->m_TypeArgs)
    {
        FailNonthrowing(m_S, "E0127", "'" + op + "' is not generic; drop the type arguments", e->m_Span);
        return true;
    }
    Expression(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    Dereference(e->m_Args[0]);
    if (Aborted())
    {
        return true;
    }
    t = e->m_Args[0]->m_Type;
    const Type& lane = *t.m_Element;
    Type produced = method->ResultType(t);
    const auto k_SameOperands = [&](size_t count)
    {
        SimdArity(e, count,
                  count == 1 ? "one " + DisplayType(t) + " argument"
                             : std::to_string(count) + " " + DisplayType(t) + " arguments");
        if (Aborted())
        {
            return;
        }
        for (size_t i = 1; i <= count; ++i)
        {
            Expression(e->m_Args[i], t);
            if (Aborted())
            {
                return;
            }
            Dereference(e->m_Args[i]);
            if (Aborted())
            {
                return;
            }
        }
    };
    if (op.starts_with("lanes_") || op == "min" || op == "max")
    {
        k_SameOperands(1);
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "min_fast" || op == "max_fast")
    {
        SimdLanesNeed(e, t, lane.Floating(), "float");
        if (Aborted())
        {
            return true;
        }
        k_SameOperands(1);
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "mul_add")
    {
        SimdLanesNeed(e, t, lane.Floating(), "float");
        if (Aborted())
        {
            return true;
        }
        k_SameOperands(2);
        if (Aborted())
        {
            return true;
        }
    }
    else if (const int k_Extra = method->m_LaneMathArgs; k_Extra >= 0)
    {
        // H7.8: per-lane agni_math_* (same bits as the scalar method on each lane).
        SimdLanesNeed(e, t, lane.Floating() && !lane.Half(), "f32 or f64");
        if (Aborted())
        {
            return true;
        }
        if (k_Extra == 0)
        {
            SimdArity(e, 0, "no arguments");
            if (Aborted())
            {
                return true;
            }
        }
        else
        {
            k_SameOperands(1);
            if (Aborted())
            {
                return true;
            }
            if (e->m_Args.size() == 2 && !(e->m_Args[1]->m_Type == t))
            {
                FailNonthrowing(m_S, "E0102",
                                op + " expects " + DisplayType(t) + ", found " + DisplayType(e->m_Args[1]->m_Type),
                                e->m_Args[1]->m_Span);
                return true;
            }
        }
    }
    else if (op == "sqrt" || op == "floor" || op == "ceil" || op == "round" || op == "trunc")
    {
        SimdLanesNeed(e, t, lane.Floating(), "float");
        if (Aborted())
        {
            return true;
        }
        SimdArity(e, 0, "no arguments");
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "abs")
    {
        SimdLanesNeed(e, t, lane.Floating() || lane.SignedInt(), "signed integer or float");
        if (Aborted())
        {
            return true;
        }
        SimdArity(e, 0, "no arguments");
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor")
    {
        SimdLanesNeed(e, t, lane.Integer(), "integer");
        if (Aborted())
        {
            return true;
        }
        SimdArity(e, 0, "no arguments");
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "store")
    {
        // Bounds-checked unaligned store of the lanes to ys[i .. i + N] (P0006).
        SimdArity(e, 2, "a " + DisplayType(SimdView(t, true)) + " and a usize index");
        if (Aborted())
        {
            return true;
        }
        Expression(e->m_Args[1], SimdView(t, true));
        if (Aborted())
        {
            return true;
        }
        Expression(e->m_Args[2], Type{"usize"});
        if (Aborted())
        {
            return true;
        }
        Dereference(e->m_Args[2]);
        if (Aborted())
        {
            return true;
        }
    }
    else if (op.starts_with("reduce_") || op == "to_array")
    {
        SimdArity(e, 0, "no arguments");
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "any" || op == "all" || op == "to_bitmask")
    {
        SimdLanesNeed(e, t, lane.Integer(), "integer (mask)");
        if (Aborted())
        {
            return true;
        }
        SimdArity(e, 0, "no arguments");
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "select")
    {
        // D897 / D908: `mask.select(a, b)` picks a's lane where the mask lane's sign bit is
        // set, else b's; a and b are one Simd type with N lanes of the mask's width.
        SimdLanesNeed(e, t, lane.Integer(), "integer (mask)");
        if (Aborted())
        {
            return true;
        }
        SimdArity(e, 2, "two Simd arguments of one type");
        if (Aborted())
        {
            return true;
        }
        Expression(e->m_Args[1]);
        if (Aborted())
        {
            return true;
        }
        Dereference(e->m_Args[1]);
        if (Aborted())
        {
            return true;
        }
        produced = e->m_Args[1]->m_Type;
        if (!produced.Simd() || produced.m_Length != t.m_Length || produced.m_Element->Bits() != lane.Bits())
        {
            FailNonthrowing(m_S, "E0102",
                            "select on a `" + DisplayType(t) + "` mask needs Simd operands of " +
                                std::to_string(t.m_Length) + " lanes of " + std::to_string(lane.Bits()) +
                                " bits, found `" + DisplayType(produced) + "`",
                            e->m_Args[1]->m_Span);
            return true;
        }
        Expression(e->m_Args[2], produced);
        if (Aborted())
        {
            return true;
        }
        Dereference(e->m_Args[2]);
        if (Aborted())
        {
            return true;
        }
    }
    else if (op == "shuffle")
    {
        SimdShuffle(e, t, produced);
        if (Aborted())
        {
            return true;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = produced;
    e->m_CastType = t;
    e->m_IsPlace = false;
    e->m_Text = "simd." + op;
    return true;
}
// `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
// array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
// E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
// indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
void Checker::SimdShuffle(E& e, const Type& t, Type& shuffled)
{
    if (e->m_Args.size() != 2 && e->m_Args.size() != 3)
    {
        FailNonthrowing(m_S, "E0127", "shuffle takes `[indices]` or `other, [indices]`", e->m_Span);
        return;
    }
    const bool k_Pair = e->m_Args.size() == 3;
    if (k_Pair)
    {
        Expression(e->m_Args[1], t);
        if (Aborted())
        {
            return;
        }
        Dereference(e->m_Args[1]);
        if (Aborted())
        {
            return;
        }
    }
    auto& indices = e->m_Args.back();
    if (indices->m_Kind != Expr::Kind::ArrayLiteral || indices->m_Args.empty() || indices->m_Args.size() > 64)
    {
        FailNonthrowing(m_S, "E0852", "shuffle indices must be an array literal of 1 to 64 constant lane numbers",
                        indices->m_Span);
        return;
    }
    const uint64_t k_Limit = k_Pair ? 2 * t.m_Length : t.m_Length;
    for (auto& index : indices->m_Args)
    {
        Expression(index, Type{"usize"});
        if (Aborted())
        {
            return;
        }
        if (!index->m_Constant || *index->m_Constant < 0 || *index->m_Constant >= static_cast<Wide>(k_Limit))
        {
            FailNonthrowing(m_S, "E0852",
                            index->m_Constant
                                ? "shuffle index " + std::to_string(static_cast<uint64_t>(*index->m_Constant)) +
                                      " is outside lanes 0.." + std::to_string(k_Limit - 1)
                                : std::string("shuffle index must be a constant lane number"),
                            index->m_Span);
            return;
        }
    }
    indices->m_Type = Type::Array(Type{"usize"}, indices->m_Args.size());
    shuffled = Type::SimdOf(*t.m_Element, indices->m_Args.size());
}
// H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
// operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
// is refused: D inherits no arithmetic or ordering.
void Checker::DistinctCompare(E& e, const Structure& d, const Type& type)
{
    // A borrowed operand (`a: &D`, `a == b`) compares its pointee, as operator_call does.
    for (auto& arg : e->m_Args)
    {
        const auto k_Given = Hint(arg);
        if (Aborted())
        {
            return;
        }
        if (k_Given && k_Given->Reference())
        {
            Expression(arg);
            if (Aborted())
            {
                return;
            }
            Dereference(arg);
            if (Aborted())
            {
                return;
            }
            Coerce(arg, type);
            if (Aborted())
            {
                return;
            }
        }
        else
        {
            Expression(arg, type);
            if (Aborted())
            {
                return;
            }
        }
    }
    const auto& op = e->m_Text;
    // Walk a distinct-of-distinct chain (`distinct Key: Id; distinct Id: u64`) down to the base
    // representation: one "distinct_repr" per link, so the T compare lowers as usual.
    std::vector<Type> chain;
    std::set<std::string> seen{d.m_Name};
    chain.push_back(d.m_Fields[0].m_Type);
    while (const auto* link = DistinctStructure(m_Program, chain.back()))
    {
        if (!seen.insert(link->m_Name).second)
        {
            break; // a cycle is the recursive by-value E0102's to report
        }
        chain.push_back(link->m_Fields[0].m_Type);
    }
    const Type& repr = chain.back();
    // R6a.7 slice 3 (spec 14): a c enum also takes `&` / `|` / `^` within itself (flags);
    // the T operation is wrapped back into E below.
    const bool k_Bitwise = d.m_CEnum && (op == "&" || op == "|" || op == "^");
    if (op != "==" && op != "!=" && !k_Bitwise)
    {
        FailNonthrowing(m_S, "E0102",
                        "operator '" + op + "' is not defined on distinct type '" + d.m_Name +
                            "' (only == / != come from its representation; use .repr())",
                        e->m_Span);
        return;
    }
    if (!repr.Numeric() && !repr.Character() && !repr.Pointer() && repr.m_Name != "bool")
    {
        FailNonthrowing(m_S, "E0102",
                        "'" + op + "' on distinct type '" + d.m_Name + "' needs it on " + DisplayType(repr), e->m_Span);
        return;
    }
    for (auto& arg : e->m_Args)
    {
        for (const Type& link : chain)
        {
            auto wrapped = MakeExpr();
            wrapped->m_Kind = Expr::Kind::PointerMethod;
            wrapped->m_Text = "distinct_repr";
            wrapped->m_Span = arg->m_Span;
            wrapped->m_Type = link;
            wrapped->m_Args.push_back(std::move(arg));
            arg = std::move(wrapped);
        }
    }
    e->m_Type = Type{"bool"};
    if (k_Bitwise)
    {
        e->m_Type = repr;
        auto wrapped = MakeExpr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = e->m_Span;
        wrapped->m_Type = type;
        wrapped->m_Args.push_back(std::move(e));
        e = std::move(wrapped);
    }
}
void Checker::BackedEnumCompare(E& e, const Enumeration& en, const Type& type)
{
    for (auto& arg : e->m_Args)
    {
        const auto k_Given = Hint(arg);
        if (Aborted())
        {
            return;
        }
        if (k_Given && k_Given->Reference())
        {
            Expression(arg);
            if (Aborted())
            {
                return;
            }
            Dereference(arg);
            if (Aborted())
            {
                return;
            }
            Coerce(arg, type);
            if (Aborted())
            {
                return;
            }
        }
        else
        {
            Expression(arg, type);
            if (Aborted())
            {
                return;
            }
        }
    }
    for (auto& arg : e->m_Args)
    {
        auto wrapped = MakeExpr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = arg->m_Span;
        wrapped->m_Type = *en.m_ReprType;
        wrapped->m_Args.push_back(std::move(arg));
        arg = std::move(wrapped);
    }
    e->m_Type = Type{"bool"};
}
// H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
// `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::Kind::PointerMethod
// (text = the method name, args as written). The view borrows the anchor reference when
// given, else the pointer's own place (scoped like `&p`), so it never outlives either.
// DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
// view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
// cut from one named `&mut` anchor are siblings that never conflict with each other; the
// caller promises they are disjoint (the unsafe obligation).
void Checker::RawView(E& e)
{
    const bool k_Split = e->m_Text == "SliceMut.from_raw_parts_split";
    const bool k_Mut = k_Split || e->m_Text == "SliceMut.from_raw_parts_mut";
    const std::string k_Spelled = e->m_Text;
    if (k_Split && e->m_Args.size() != 3)
    {
        FailNonthrowing(m_S, "E0127", "SliceMut.from_raw_parts_split takes (anchor, pointer, length)", e->m_Span);
        return;
    }
    if (k_Split && e->m_Args[0]->m_Kind != Expr::Kind::Name)
    {
        FailNonthrowing(m_S, "E0102",
                        "a split anchor must be a named `&mut` reference or view (a local or "
                        "parameter), not an expression",
                        e->m_Args[0]->m_Span);
        return;
    }
    if (m_UnsafeDepth == 0)
    {
        RecordRuleFailure(*this, m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                          "'" + k_Spelled +
                              "' requires an `unsafe { }` block (p must be non-null, aligned and point "
                              "to len initialized values in one allocation" +
                              (k_Mut ? std::string(", not aliased while the view lives") : "") + ")",
                          "unsafe-operation",
                          "Verify the operation's safety requirements before introducing an unsafe block.");
        return;
    }
    if (e->m_Args.size() != 2 && e->m_Args.size() != 3)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + " takes ([anchor,] pointer, length)", e->m_Span);
        return;
    }
    const bool k_Anchored = e->m_Args.size() == 3;
    if (k_Anchored)
    {
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        const auto& anchor = e->m_Args[0]->m_Type;
        if (k_Mut ? anchor.m_Form != Type::Form::MutableReference : !anchor.Reference())
        {
            FailNonthrowing(m_S, "E0102",
                            k_Spelled + "'s anchor must be " + (k_Mut ? "a `&mut` reference" : "a reference") +
                                " the view borrows from",
                            e->m_Args[0]->m_Span);
            return;
        }
    }
    auto& pointer = e->m_Args[k_Anchored ? 1 : 0];
    Expression(pointer);
    if (Aborted())
    {
        return;
    }
    if (!pointer->m_Type.Pointer())
    {
        FailNonthrowing(m_S, "E0102", k_Spelled + " takes a raw pointer to the first element", pointer->m_Span);
        return;
    }
    if (k_Mut && pointer->m_Type.m_Form != Type::Form::Pointer)
    {
        FailNonthrowing(m_S, "E0102", k_Spelled + " needs a `T*`, not `const T*`", pointer->m_Span);
        return;
    }
    const Type k_Element = *pointer->m_Type.m_Element;
    if (k_Element == Type{"void"})
    {
        FailNonthrowing(m_S, "E0102", k_Spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                        pointer->m_Span);
        return;
    }
    if (e->m_TypeArgs)
    { // RF1.j (F-016): `Slice<T>.from_raw_parts`: T is the element
        if (const auto* code = BuiltinArgumentError(*e, 1))
        {
            FailNonthrowing(m_S, code, k_Spelled + " takes one type argument (the element)", e->m_Span);
            return;
        }
        const Type k_Written =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return;
        }
        if (k_Written != k_Element)
        {
            FailNonthrowing(m_S, "E0102",
                            k_Spelled + "<" + DisplayType(k_Written) + "> needs a pointer to `" +
                                DisplayType(k_Written) + "`, found `" + DisplayType(pointer->m_Type) + "`",
                            pointer->m_Span);
            return;
        }
        e->m_TypeArgs = nullptr;
        e->m_TypeArgsOnType = false;
    }
    // RF1.j (F-016, D1028): an unanchored view of `p.cast<u8>()` / `p.add(n)` borrows the
    // root pointer place `p`, as if the chain were bound to a local first.
    if (!k_Anchored && !pointer->m_IsPlace && !RawViewPointerRoot(*pointer))
    {
        RecordRuleFailure(*this, m_S, DiagnosticRules::k_PointerAnchor, pointer->m_Span,
                          "a view without an anchor borrows its pointer; bind the pointer to a local "
                          "first or pass an anchor",
                          "borrow-pointer",
                          "The checker needs a stable pointer location. Bind the pointer before "
                          "constructing the view and keep its backing storage alive.",
                          {}, {{"expression", pointer->m_Span, "this pointer expression has no tracked root"}});
        return;
    }
    Expression(e->m_Args[k_Anchored ? 2 : 1], Type{"usize"});
    if (Aborted())
    {
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = k_Split ? "from_raw_parts_split" : k_Mut ? "from_raw_parts_mut" : "from_raw_parts";
    e->m_Type = Type::Compose(k_Mut ? Type::Form::MutableReference : Type::Form::SharedReference,
                              Type::Array(k_Element, Type::k_Unsized));
    e->m_IsPlace = false;
}

} // namespace Agni
