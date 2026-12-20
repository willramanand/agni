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

namespace Agni {

namespace {
void record_rule_failure(Checker& checker, Source& source, diagnostic_rules::Rule rule, Span span,
                         std::string message, std::string operation, std::string note,
                         std::string place = {},
                         std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
    auto diagnostic = diagnostic_rules::error(source, rule, span, std::move(message),
                                              std::move(operation), std::move(note));
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins) {
        if (item.span.m_Start < item.span.m_End && item.span.m_End <= source.m_Text.size()) {
            facts.m_Origin.push_back({item.role, source.Locate(item.span), item.message});
        }
    }
    checker.record_stop(source, std::move(diagnostic));
}
}  // namespace

// `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
// name: {T, the member}, else nothing.
std::optional<std::pair<Type, std::string>> Checker::int_static(const Expr& e) const {
    if (!simple_type_member_call(e) || e.m_TypeArgs || scopes.HasLocalRoot(e.m_Text)) {
        return std::nullopt;
    }
    const auto dot = e.m_Text.find('.');
    if (dot == std::string::npos || e.m_Text.find('.', dot + 1) != std::string::npos) {
        return std::nullopt;
    }
    const Type t{e.m_Text.substr(0, dot)};
    std::string member = e.m_Text.substr(dot + 1);
    if (!t.Integer() ||
        (member != "from_be" && member != "from_le" && member != "from_le_bytes" &&
         member != "from_be_bytes" && member != "from_ne_bytes")) {
        return std::nullopt;
    }
    return std::pair{t, std::move(member)};
}
// A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
// the method (its constant receiver folds); false leaves `e` untouched.
bool Checker::int_constant_call(E& e) {
    const auto dot = e->m_Text.find_last_of('.');
    const IntegerMethod* info = nullptr;
    if (e->m_Kind == Expr::Kind::Call && dot != std::string::npos && !e->m_TypeArgs) {
        info = FindIntegerMethod(std::string_view(e->m_Text).substr(dot + 1));
        if (!info) {
            return false;
        }
        auto object = make_expr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e->m_Text.substr(0, dot);
        object->m_ModuleSegments = e->m_ModuleSegments;
        object->m_Span = e->m_Span;
        const auto self_hint = hint_uncached(object);
        if (aborted()) {
            return true;
        }
        if (!self_hint || !IsIntegerReceiver(*self_hint)) {
            return false;
        }
        info->RegisterHint(*self_hint);
        invalidate_hint(e.Get());
        e->m_Text = e->m_Text.substr(dot + 1);
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Args.insert(e->m_Args.begin(), std::move(object));
    }
    return e->m_Kind == Expr::Kind::MethodCall && int_method(e, info);
}
// `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
// false when `e` is neither.
// H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
// methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::Kind::PointerMethod
// "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
// integer type T); a constant operand folds here, so constants and run time agree.
bool Checker::int_method(E& e, const IntegerMethod* info) {
    Type t;
    std::string op;
    if (auto found = int_static(*e)) {
        t = found->first;
        op = std::move(found->second);
        if (e->m_Args.size() != 1) {
            fail_nonthrowing(
                s, "E0127",
                e->m_Text + " takes one " +
                    display_type(op.ends_with("_bytes") ? IntegerBytesType(t) : t) + " value",
                e->m_Span);
            return true;
        }
        expression(e->m_Args[0], op.ends_with("_bytes") ? IntegerBytesType(t) : t);
        if (aborted()) {
            return true;
        }
        if (op == "from_be" || op == "from_le") {
            dereference(e->m_Args[0]);
            if (aborted()) {
                return true;
            }
        }
    } else if (e->m_Kind == Expr::Kind::MethodCall && !e->m_Args.empty()) {
        const auto self_hint = hint(e->m_Args[0]);
        if (aborted()) {
            return true;
        }
        if (!self_hint || !IsIntegerReceiver(*self_hint)) {
            return false;
        }
        if (!info) {
            info = FindIntegerMethod(e->m_Text);
            if (!info) {
                return false;
            }
        }
        info->RegisterHint(*self_hint);
        op = e->m_Text;
        if (e->m_TypeArgs) {
            fail_nonthrowing(s, "E0127", "'" + op + "' is not generic; drop the type arguments",
                             e->m_Span);
            return true;
        }
        if (e->m_Args.size() != (info->count ? 2u : 1u)) {
            fail_nonthrowing(
                s, "E0127",
                op + (info->count ? " takes one u32 argument" : " takes no arguments"), e->m_Span);
            return true;
        }
        expression(e->m_Args[0]);
        if (aborted()) {
            return true;
        }
        dereference(e->m_Args[0]);
        if (aborted()) {
            return true;
        }
        t = e->m_Args[0]->m_Type;
        if (info->unsigned_only && t.SignedInt()) {
            fail_nonthrowing(s, "E0102",
                             op + " needs an unsigned integer; `" + display_type(t) +
                                 "` is signed (cast to the unsigned type of the same width)",
                             e->m_Span);
            return true;
        }
        if (info->count) {
            expression(e->m_Args[1], Type{"u32"});
            if (aborted()) {
                return true;
            }
            dereference(e->m_Args[1]);
            if (aborted()) {
                return true;
            }
        }
    } else {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = info ? info->ResultType(t) : t;
    e->m_CastType = t;
    e->m_IsPlace = false;
    e->m_Text = "int." + op;
    if (e->m_Type.Integer() || e->m_Type.m_Name == "bool") {
        const auto& arg = e->m_Args[0];
        const bool counted = e->m_Args.size() == 2;
        if (arg->m_Constant && (!counted || e->m_Args[1]->m_Constant)) {
            const auto folded = FoldIntegerMethod(
                program, s, op, *arg->m_Constant, counted ? *e->m_Args[1]->m_Constant : Wide{0}, t,
                e->m_Span);
            if (aborted()) {
                return true;
            }
            if (folded) {
                e->m_Constant = *folded;
            }
        } else if (op.ends_with("_bytes") && op.starts_with("from_") &&
                   arg->m_Kind == Expr::Kind::ArrayLiteral) {
            if (const auto folded = FoldIntegerBytes(op, *arg, t)) {
                e->m_Constant = *folded;
            }
        }
    }
    return true;
}
// H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
// `x.op(..)` becomes Expr::Kind::PointerMethod "float.<op>" (args = the receiver + its operands,
// cast_type = the float type). Transcendentals call the correctly-rounded crux_math_*
// runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
Type Checker::float_method_type(Type receiver, const FloatMethod& method, Span span) {
    while (receiver.Reference()) {
        receiver = *receiver.m_Element;
    }
    if (method.returns_pair) {
        return program.m_Navigating ? Type::Tuple({receiver, receiver})
                                  : MakeTuple(program, &unit, {receiver, receiver}, span);
    }
    return receiver;
}
// `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
bool Checker::float_method(E& e) {
    if (e->m_Kind != Expr::Kind::MethodCall || e->m_Args.empty()) {
        return false;
    }
    const auto self_hint = hint(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    const auto* method = self_hint ? FindFloatMethod(*self_hint, e->m_Text) : nullptr;
    if (!method) {
        return false;
    }
    // Register the inferred pair before argument checking, including on failures.
    if (method->returns_pair) {
        float_method_type(*self_hint, *method);
        if (aborted()) {
            return true;
        }
    }
    const std::string op = e->m_Text;
    using FloatArgs = FloatMethod::Args;
    const FloatArgs args = method->args;
    if (e->m_TypeArgs) {
        fail_nonthrowing(s, "E0127", "'" + op + "' is not generic; drop the type arguments",
                         e->m_Span);
        return true;
    }
    expression(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    dereference(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    const Type t = e->m_Args[0]->m_Type;
    const size_t count = args == FloatArgs::kNone ? 0 : args == FloatArgs::kSameTwo ? 2 : 1;
    const Type operand = args == FloatArgs::kI32 ? Type{"i32"} : t;
    if (e->m_Args.size() != count + 1) {
        fail_nonthrowing(s, "E0127",
                         op + (count == 0   ? std::string(" takes no arguments")
                               : count == 1 ? " takes one " + display_type(operand) + " argument"
                                            : " takes two " + display_type(operand) + " arguments"),
                         e->m_Span);
        return true;
    }
    for (size_t i = 1; i <= count; ++i) {
        expression(e->m_Args[i], operand);
        if (aborted()) {
            return true;
        }
        dereference(e->m_Args[i]);
        if (aborted()) {
            return true;
        }
        if (!(e->m_Args[i]->m_Type == operand)) {
            fail_nonthrowing(s, "E0102",
                             op + " expects " + display_type(operand) + ", found " +
                                 display_type(e->m_Args[i]->m_Type),
                             e->m_Args[i]->m_Span);
            return true;
        }
    }
    // so-0 (h7-7f nit): constant bounds that always panic P0011 (lo > hi or a NaN bound) are
    // E0501, like the other constant forms of a runtime panic.
    if (op == "clamp" && e->m_Args.size() == 3 && e->m_Args[1]->m_FloatingConstant &&
        e->m_Args[2]->m_FloatingConstant &&
        !(*e->m_Args[1]->m_FloatingConstant <= *e->m_Args[2]->m_FloatingConstant)) {
        fail_nonthrowing(
            s, "E0501",
            "clamp bounds are constant and always panic P0011: needs lo <= hi, neither NaN",
            e->m_Span);
        return true;
    }
    const Type result_type = float_method_type(t, *method, e->m_Span);
    if (aborted()) {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = result_type;
    e->m_CastType = t;
    e->m_IsPlace = false;
    e->m_Text = "float." + op;
    return true;
}
// H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
// `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
void Checker::simd_binary(E& e, bool logical, bool compare, bool shift) {
    const auto& op = e->m_Text;
    const Type t = e->m_Args[0]->m_Type;
    if (logical || compare) {
        fail_nonthrowing(s, "E0102",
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
    const size_t scalar = !t.Simd() ? 0 : !right.Simd() ? 1 : 2;
    const Type vector = scalar == 0 ? right : t;
    if (scalar == 2 ? !(right == t)
                    : !vector.Simd() || !(e->m_Args[scalar]->m_Type == *vector.m_Element) ||
                          (shift && scalar == 0)) {
        const std::string found =
            "found `" + display_type(t) + "` and `" + display_type(right) + "`";
        if (scalar != 2 && vector.Simd() && !(shift && scalar == 0)) {
            fail_nonthrowing(s, "E0102",
                             "operator '" + op + "' broadcasts a scalar of the lane type `" +
                                 display_type(*vector.m_Element) +
                                 "` only (no implicit conversion); " + found,
                             e->m_Args[scalar]->m_Span);
            return;
        }
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' needs two values of one Simd type" +
                             (shift ? std::string(" or a lane-type scalar shift count")
                                    : std::string(" or a Simd and a lane-type scalar")) +
                             "; " + found,
                         e->m_Span);
        return;
    }
    if (scalar != 2) {
        auto splat = make_expr();
        splat->m_Kind = Expr::Kind::PointerMethod;
        splat->m_Text = "simd.splat";
        splat->m_Span = e->m_Args[scalar]->m_Span;
        splat->m_Type = vector;
        splat->m_CastType = vector;
        splat->m_IsPlace = false;
        splat->m_Args.push_back(std::move(e->m_Args[scalar]));
        e->m_Args[scalar] = std::move(splat);
    }
    const Type& lane = *vector.m_Element;
    const bool wrapping = op == "+%" || op == "-%" || op == "*%";
    if (lane.Floating() ? op != "+" && op != "-" && op != "*" && op != "/"
                        : !(wrapping || shift || op == "+" || op == "-" || op == "*" ||
                            op == "/" || op == "%" || op == "&" || op == "|" || op == "^")) {
        fail_nonthrowing(
            s, "E0102",
            "operator '" + op + "' does not apply to `" + display_type(vector) + "` lanes",
            e->m_Span);
        return;
    }
    e->m_Type = vector;
}
// H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
// compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
// `TxN` alias) become Expr::Kind::PointerMethod "simd.<op>" (args = the receiver first, then the
// arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
// never a constant (lowering builds it per lane, also at O0).
Type Checker::simd_receiver(Type receiver) {
    while (receiver.Reference()) {
        receiver = *receiver.m_Element;
    }
    return receiver;
}
// `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
// member}, else nothing.
std::optional<std::pair<Type, std::string>> Checker::simd_static(const Expr& e) const {
    if (!simple_type_member_call(e) || e.m_TypeArgs || scopes.HasLocalRoot(e.m_Text)) {
        return std::nullopt;
    }
    const auto dot = e.m_Text.find('.');
    if (dot == std::string::npos || e.m_Text.find('.', dot + 1) != std::string::npos) {
        return std::nullopt;
    }
    const auto root = e.m_Text.substr(0, dot);
    std::string member = e.m_Text.substr(dot + 1);
    if (member != "splat" && member != "from_array" && member != "load") {
        return std::nullopt;
    }
    if (const auto alias = SimdAlias(root); alias && !ShadowsSimd(program, unit, root)) {
        return std::pair{Type::SimdOf(CanonicalType(alias->first), alias->second),
                         std::move(member)};
    }
    // `type V3 = Simd<f32, 3>;` names a Simd of any lane count (spec SIMD rule 1): the only
    // spelling with static members when N is not a `TxN` name.
    if (const auto named = FindVisibleAlias(program, unit, root);
        named && named->alias.m_Generics.empty() && named->alias.m_Resolved &&
        named->alias.m_Resolved->Simd()) {
        return std::pair{*named->alias.m_Resolved, std::move(member)};
    }
    return std::nullopt;
}
void Checker::simd_arity(const E& e, size_t count, const std::string& what) {
    if (e->m_Args.size() != count + 1) {
        fail_nonthrowing(s, "E0127", e->m_Text + " takes " + what, e->m_Span);
        return;
    }
}
void Checker::simd_lanes_need(const E& e, const Type& t, bool ok, const std::string& what) {
    if (!ok) {
        fail_nonthrowing(s, "E0102",
                         e->m_Text + " needs " + what + " lanes; `" + display_type(t) + "` has " +
                             display_type(*t.m_Element) + " lanes",
                         e->m_Span);
        return;
    }
}
// `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
// false when `e` is neither.
bool Checker::simd_method(E& e) {
    Type t;
    std::string op;
    if (auto found = simd_static(*e)) {
        t = found->first;
        op = std::move(found->second);
        if (op == "load") {
            // Bounds-checked unaligned load of lanes xs[i .. i + N] (P0006).
            if (e->m_Args.size() != 2) {
                fail_nonthrowing(s, "E0127",
                                 e->m_Text + " takes a " + display_type(SimdView(t, false)) +
                                     " and a usize index",
                                 e->m_Span);
                return true;
            }
            expression(e->m_Args[0], SimdView(t, false));
            if (aborted()) {
                return true;
            }
            expression(e->m_Args[1], Type{"usize"});
            if (aborted()) {
                return true;
            }
            dereference(e->m_Args[1]);
            if (aborted()) {
                return true;
            }
        } else if (e->m_Args.size() != 1) {
            fail_nonthrowing(
                s, "E0127",
                e->m_Text + " takes one " +
                    display_type(op == "splat" ? *t.m_Element : Type::Array(*t.m_Element, t.m_Length)) +
                    " value",
                e->m_Span);
            return true;
        }
        if (op != "load") {
            expression(e->m_Args[0],
                       op == "splat" ? *t.m_Element : Type::Array(*t.m_Element, t.m_Length));
            if (aborted()) {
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
    if (e->m_Kind != Expr::Kind::MethodCall || e->m_Args.empty()) {
        return false;
    }
    const auto self_hint = hint(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    const auto* method = self_hint ? FindSimdMethod(*self_hint, e->m_Text) : nullptr;
    if (!method) {
        return false;
    }
    method->RegisterHint(*self_hint);
    op = e->m_Text;
    if (e->m_TypeArgs) {
        fail_nonthrowing(s, "E0127", "'" + op + "' is not generic; drop the type arguments",
                         e->m_Span);
        return true;
    }
    expression(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    dereference(e->m_Args[0]);
    if (aborted()) {
        return true;
    }
    t = e->m_Args[0]->m_Type;
    const Type& lane = *t.m_Element;
    Type produced = method->ResultType(t);
    const auto same_operands = [&](size_t count) {
        simd_arity(e, count,
                   count == 1 ? "one " + display_type(t) + " argument"
                              : std::to_string(count) + " " + display_type(t) + " arguments");
        if (aborted()) {
            return;
        }
        for (size_t i = 1; i <= count; ++i) {
            expression(e->m_Args[i], t);
            if (aborted()) {
                return;
            }
            dereference(e->m_Args[i]);
            if (aborted()) {
                return;
            }
        }
    };
    if (op.starts_with("lanes_") || op == "min" || op == "max") {
        same_operands(1);
        if (aborted()) {
            return true;
        }
    } else if (op == "mul_add") {
        simd_lanes_need(e, t, lane.Floating(), "float");
        if (aborted()) {
            return true;
        }
        same_operands(2);
        if (aborted()) {
            return true;
        }
    } else if (const int extra = method->lane_math_args; extra >= 0) {
        // H7.8: per-lane crux_math_* (same bits as the scalar method on each lane).
        simd_lanes_need(e, t, lane.Floating() && !lane.Half(), "f32 or f64");
        if (aborted()) {
            return true;
        }
        if (extra == 0) {
            simd_arity(e, 0, "no arguments");
            if (aborted()) {
                return true;
            }
        } else {
            same_operands(1);
            if (aborted()) {
                return true;
            }
            if (e->m_Args.size() == 2 && !(e->m_Args[1]->m_Type == t)) {
                fail_nonthrowing(s, "E0102",
                                 op + " expects " + display_type(t) + ", found " +
                                     display_type(e->m_Args[1]->m_Type),
                                 e->m_Args[1]->m_Span);
                return true;
            }
        }
    } else if (op == "sqrt" || op == "floor" || op == "ceil" || op == "round" ||
               op == "trunc") {
        simd_lanes_need(e, t, lane.Floating(), "float");
        if (aborted()) {
            return true;
        }
        simd_arity(e, 0, "no arguments");
        if (aborted()) {
            return true;
        }
    } else if (op == "abs") {
        simd_lanes_need(e, t, lane.Floating() || lane.SignedInt(), "signed integer or float");
        if (aborted()) {
            return true;
        }
        simd_arity(e, 0, "no arguments");
        if (aborted()) {
            return true;
        }
    } else if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor") {
        simd_lanes_need(e, t, lane.Integer(), "integer");
        if (aborted()) {
            return true;
        }
        simd_arity(e, 0, "no arguments");
        if (aborted()) {
            return true;
        }
    } else if (op == "store") {
        // Bounds-checked unaligned store of the lanes to ys[i .. i + N] (P0006).
        simd_arity(e, 2, "a " + display_type(SimdView(t, true)) + " and a usize index");
        if (aborted()) {
            return true;
        }
        expression(e->m_Args[1], SimdView(t, true));
        if (aborted()) {
            return true;
        }
        expression(e->m_Args[2], Type{"usize"});
        if (aborted()) {
            return true;
        }
        dereference(e->m_Args[2]);
        if (aborted()) {
            return true;
        }
    } else if (op.starts_with("reduce_") || op == "to_array") {
        simd_arity(e, 0, "no arguments");
        if (aborted()) {
            return true;
        }
    } else if (op == "any" || op == "all") {
        simd_lanes_need(e, t, lane.Integer(), "integer (mask)");
        if (aborted()) {
            return true;
        }
        simd_arity(e, 0, "no arguments");
        if (aborted()) {
            return true;
        }
    } else if (op == "select") {
        // D897 / D908: `mask.select(a, b)` picks a's lane where the mask lane's sign bit is
        // set, else b's; a and b are one Simd type with N lanes of the mask's width.
        simd_lanes_need(e, t, lane.Integer(), "integer (mask)");
        if (aborted()) {
            return true;
        }
        simd_arity(e, 2, "two Simd arguments of one type");
        if (aborted()) {
            return true;
        }
        expression(e->m_Args[1]);
        if (aborted()) {
            return true;
        }
        dereference(e->m_Args[1]);
        if (aborted()) {
            return true;
        }
        produced = e->m_Args[1]->m_Type;
        if (!produced.Simd() || produced.m_Length != t.m_Length ||
            produced.m_Element->Bits() != lane.Bits()) {
            fail_nonthrowing(s, "E0102",
                             "select on a `" + display_type(t) + "` mask needs Simd operands of " +
                                 std::to_string(t.m_Length) + " lanes of " +
                                 std::to_string(lane.Bits()) + " bits, found `" +
                                 display_type(produced) + "`",
                             e->m_Args[1]->m_Span);
            return true;
        }
        expression(e->m_Args[2], produced);
        if (aborted()) {
            return true;
        }
        dereference(e->m_Args[2]);
        if (aborted()) {
            return true;
        }
    } else if (op == "shuffle") {
        simd_shuffle(e, t, produced);
        if (aborted()) {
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
void Checker::simd_shuffle(E& e, const Type& t, Type& shuffled) {
    if (e->m_Args.size() != 2 && e->m_Args.size() != 3) {
        fail_nonthrowing(s, "E0127", "shuffle takes `[indices]` or `other, [indices]`", e->m_Span);
        return;
    }
    const bool pair = e->m_Args.size() == 3;
    if (pair) {
        expression(e->m_Args[1], t);
        if (aborted()) {
            return;
        }
        dereference(e->m_Args[1]);
        if (aborted()) {
            return;
        }
    }
    auto& indices = e->m_Args.back();
    if (indices->m_Kind != Expr::Kind::ArrayLiteral || indices->m_Args.empty() ||
        indices->m_Args.size() > 64) {
        fail_nonthrowing(
            s, "E0852",
            "shuffle indices must be an array literal of 1 to 64 constant lane numbers",
            indices->m_Span);
        return;
    }
    const uint64_t limit = pair ? 2 * t.m_Length : t.m_Length;
    for (auto& index : indices->m_Args) {
        expression(index, Type{"usize"});
        if (aborted()) {
            return;
        }
        if (!index->m_Constant || *index->m_Constant < 0 ||
            *index->m_Constant >= static_cast<Wide>(limit)) {
            fail_nonthrowing(s, "E0852",
                             index->m_Constant
                                 ? "shuffle index " +
                                       std::to_string(static_cast<uint64_t>(*index->m_Constant)) +
                                       " is outside lanes 0.." + std::to_string(limit - 1)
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
void Checker::distinct_compare(E& e, const Structure& d, const Type& type) {
    // A borrowed operand (`a: &D`, `a == b`) compares its pointee, as operator_call does.
    for (auto& arg : e->m_Args) {
        const auto given = hint(arg);
        if (aborted()) {
            return;
        }
        if (given && given->Reference()) {
            expression(arg);
            if (aborted()) {
                return;
            }
            dereference(arg);
            if (aborted()) {
                return;
            }
            coerce(arg, type);
            if (aborted()) {
                return;
            }
        } else {
            expression(arg, type);
            if (aborted()) {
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
    while (const auto* link = DistinctStructure(program, chain.back())) {
        if (!seen.insert(link->m_Name).second) {
            break; // a cycle is the recursive by-value E0102's to report
        }
        chain.push_back(link->m_Fields[0].m_Type);
    }
    const Type& repr = chain.back();
    // R6a.7 slice 3 (spec 14): a c enum also takes `&` / `|` / `^` within itself (flags);
    // the T operation is wrapped back into E below.
    const bool bitwise = d.m_CEnum && (op == "&" || op == "|" || op == "^");
    if (op != "==" && op != "!=" && !bitwise) {
        fail_nonthrowing(s, "E0102",
                         "operator '" + op + "' is not defined on distinct type '" + d.m_Name +
                             "' (only == / != come from its representation; use .repr())",
                         e->m_Span);
        return;
    }
    if (!repr.Numeric() && !repr.Character() && !repr.Pointer() && repr.m_Name != "bool") {
        fail_nonthrowing(s, "E0102",
                         "'" + op + "' on distinct type '" + d.m_Name + "' needs it on " +
                             display_type(repr),
                         e->m_Span);
        return;
    }
    for (auto& arg : e->m_Args) {
        for (const Type& link : chain) {
            auto wrapped = make_expr();
            wrapped->m_Kind = Expr::Kind::PointerMethod;
            wrapped->m_Text = "distinct_repr";
            wrapped->m_Span = arg->m_Span;
            wrapped->m_Type = link;
            wrapped->m_Args.push_back(std::move(arg));
            arg = std::move(wrapped);
        }
    }
    e->m_Type = Type{"bool"};
    if (bitwise) {
        e->m_Type = repr;
        auto wrapped = make_expr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = e->m_Span;
        wrapped->m_Type = type;
        wrapped->m_Args.push_back(std::move(e));
        e = std::move(wrapped);
    }
}
void Checker::backed_enum_compare(E& e, const Enumeration& en, const Type& type) {
    for (auto& arg : e->m_Args) {
        const auto given = hint(arg);
        if (aborted()) {
            return;
        }
        if (given && given->Reference()) {
            expression(arg);
            if (aborted()) {
                return;
            }
            dereference(arg);
            if (aborted()) {
                return;
            }
            coerce(arg, type);
            if (aborted()) {
                return;
            }
        } else {
            expression(arg, type);
            if (aborted()) {
                return;
            }
        }
    }
    for (auto& arg : e->m_Args) {
        auto wrapped = make_expr();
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
void Checker::raw_view(E& e) {
    const bool split = e->m_Text == "SliceMut.from_raw_parts_split";
    const bool mut = split || e->m_Text == "SliceMut.from_raw_parts_mut";
    const std::string spelled = e->m_Text;
    if (split && e->m_Args.size() != 3) {
        fail_nonthrowing(s, "E0127",
                         "SliceMut.from_raw_parts_split takes (anchor, pointer, length)", e->m_Span);
        return;
    }
    if (split && e->m_Args[0]->m_Kind != Expr::Kind::Name) {
        fail_nonthrowing(s, "E0102",
                         "a split anchor must be a named `&mut` reference or view (a local or "
                         "parameter), not an expression",
                         e->m_Args[0]->m_Span);
        return;
    }
    if (unsafe_depth == 0) {
        record_rule_failure(
            *this, s, diagnostic_rules::missing_unsafe, e->m_Span,
            "'" + spelled +
                "' requires an `unsafe { }` block (p must be non-null, aligned and point "
                "to len initialized values in one allocation" +
                (mut ? std::string(", not aliased while the view lives") : "") + ")",
            "unsafe-operation",
            "Verify the operation's safety requirements before introducing an unsafe block.");
        return;
    }
    if (e->m_Args.size() != 2 && e->m_Args.size() != 3) {
        fail_nonthrowing(s, "E0127", spelled + " takes ([anchor,] pointer, length)", e->m_Span);
        return;
    }
    const bool anchored = e->m_Args.size() == 3;
    if (anchored) {
        expression(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        const auto& anchor = e->m_Args[0]->m_Type;
        if (mut ? anchor.m_Form != Type::Form::MutableReference : !anchor.Reference()) {
            fail_nonthrowing(s, "E0102",
                             spelled + "'s anchor must be " +
                                 (mut ? "a `&mut` reference" : "a reference") +
                                 " the view borrows from",
                             e->m_Args[0]->m_Span);
            return;
        }
    }
    auto& pointer = e->m_Args[anchored ? 1 : 0];
    expression(pointer);
    if (aborted()) {
        return;
    }
    if (!pointer->m_Type.Pointer()) {
        fail_nonthrowing(s, "E0102", spelled + " takes a raw pointer to the first element",
                         pointer->m_Span);
        return;
    }
    if (mut && pointer->m_Type.m_Form != Type::Form::Pointer) {
        fail_nonthrowing(s, "E0102", spelled + " needs a `T*`, not `const T*`", pointer->m_Span);
        return;
    }
    const Type element = *pointer->m_Type.m_Element;
    if (element == Type{"void"}) {
        fail_nonthrowing(s, "E0102",
                         spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                         pointer->m_Span);
        return;
    }
    if (e->m_TypeArgs) { // RF1.j (F-016): `Slice<T>.from_raw_parts`: T is the element
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            fail_nonthrowing(s, code, spelled + " takes one type argument (the element)",
                             e->m_Span);
            return;
        }
        const Type written = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (aborted()) {
            return;
        }
        if (written != element) {
            fail_nonthrowing(s, "E0102",
                             spelled + "<" + display_type(written) + "> needs a pointer to `" +
                                 display_type(written) + "`, found `" +
                                 display_type(pointer->m_Type) + "`",
                             pointer->m_Span);
            return;
        }
        e->m_TypeArgs = nullptr;
        e->m_TypeArgsOnType = false;
    }
    // RF1.j (F-016, D1028): an unanchored view of `p.cast<u8>()` / `p.add(n)` borrows the
    // root pointer place `p`, as if the chain were bound to a local first.
    if (!anchored && !pointer->m_IsPlace && !RawViewPointerRoot(*pointer)) {
        record_rule_failure(
            *this, s, diagnostic_rules::pointer_anchor, pointer->m_Span,
            "a view without an anchor borrows its pointer; bind the pointer to a local "
            "first or pass an anchor",
            "borrow-pointer",
            "The checker needs a stable pointer location. Bind the pointer before "
            "constructing the view and keep its backing storage alive.",
            {}, {{"expression", pointer->m_Span, "this pointer expression has no tracked root"}});
        return;
    }
    expression(e->m_Args[anchored ? 2 : 1], Type{"usize"});
    if (aborted()) {
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = split ? "from_raw_parts_split" : mut ? "from_raw_parts_mut" : "from_raw_parts";
    e->m_Type = Type::Compose(mut ? Type::Form::MutableReference : Type::Form::SharedReference,
                            Type::Array(element, Type::k_Unsized));
    e->m_IsPlace = false;
}

}  // namespace Agni
