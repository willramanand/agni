#include "lowering/backend.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/Span.hpp"
#include "target.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::lowering {
Value Backend::cast(const Value& v, const Type& from, const Type& to, Span span,
                    std::optional<Wide> bound) {
    if (from == to) {
        return v;
    }
    if (from.Simd()) {
        // H7.3 (spec SIMD rule 4): lane by lane with the scalar `as` rules, so each lane keeps
        // its check (P0004); O2 merges the lanes back into vector code.
        auto out = fn.poison(ir(to));
        for (uint64_t i = 0; i < from.m_Length; ++i) {
            const auto index = fn.integer(types.i64(), std::to_string(i));
            const auto lane = cast(fn.extract_element(v, index), *from.m_Element, *to.m_Element, span);
            out = fn.insert_element(out, lane, index);
        }
        return out;
    }
    if (from.Character()) {
        // A char is its u32 scalar: `as u32` is no instruction, other widths cast from u32.
        return cast(v, Type{"u32"}, to, span);
    }
    const auto target = ir(to);
    auto bits = [&](IrType type, double x) { return fn.floating_constant(type, FloatingBits(x)); };
    // A finite value past +-max of a narrower float traps (P0004), +-inf and NaN pass.
    auto guard_finite_range = [&](double max) {
        auto lower = fn.fcmp(FPred::Olt, v, bits(v.type, -max));
        auto upper = fn.fcmp(FPred::Ogt, v, bits(v.type, max));
        auto beyond = fn.binary(BinOp::Or, lower, upper);
        auto pos_inf =
            fn.fcmp(FPred::Oeq, v, bits(v.type, std::numeric_limits<double>::infinity()));
        auto neg_inf =
            fn.fcmp(FPred::Oeq, v, bits(v.type, -std::numeric_limits<double>::infinity()));
        auto infinite = fn.binary(BinOp::Or, pos_inf, neg_inf);
        auto finite = fn.binary(BinOp::Xor, infinite, fn.boolean(true));
        guard(fn.binary(BinOp::And, beyond, finite), "P0004", span);
    };
    if (from.Half()) {
        // H7.2: f16 / bf16 widen exactly; every other target converts from that f32.
        if (to.m_Name == "f64") {
            return fn.cast(CastOp::FPExt, v, target);
        }
        auto wide = fn.cast(CastOp::FPExt, v, types.f32());
        return to.m_Name == "f32" ? wide : cast(wide, Type{"f32"}, to, span);
    }
    if (to.Half()) {
        // H7.2 (D900): one rounding. Integers go through f64 (exact up to 2^53; past that f16
        // is inf anyway, bf16 may round twice: history.md#hardening-debt), floats fptrunc directly.
        if (from.Integer()) {
            const Wide overflow =
                to.m_Name == "f16" ? Wide{65520} : (Wide{1} << 128) - (Wide{1} << 119);
            if (Maximum(from) >= overflow) {
                auto high = fn.icmp(from.SignedInt() ? Pred::Sge : Pred::Uge, v,
                                    fn.integer(v.type, WideDecimal(overflow)));
                if (from.SignedInt() && Minimum(from) <= -overflow) {
                    auto low = fn.icmp(Pred::Sle, v, fn.integer(v.type, WideDecimal(-overflow)));
                    high = fn.binary(BinOp::Or, high, low);
                }
                guard(high, "P0004", span);
            }
            auto wide =
                fn.cast(from.SignedInt() ? CastOp::SIToFP : CastOp::UIToFP, v, types.f64());
            return fn.cast(CastOp::FPTrunc, wide, target);
        }
        guard_finite_range(*HalfMax(to));
        return fn.cast(CastOp::FPTrunc, v, target);
    }
    if (from.Integer() && to.Floating()) {
        // D51: values that round to +inf as f32 (only u128 reaches 2^128 - 2^103) trap.
        if (to.m_Name == "f32" && Maximum(from) >= F32OverflowInteger()) {
            auto inf = fn.icmp(from.SignedInt() ? Pred::Sge : Pred::Uge, v,
                               fn.integer(v.type, WideDecimal(F32OverflowInteger())));
            guard(inf, "P0004", span);
        }
        return fn.cast(from.SignedInt() ? CastOp::SIToFP : CastOp::UIToFP, v, target);
    }
    if (from.Floating() && to.Integer()) {
        // Truncate, then check (floating_in_integer_range): valid iff min - 1 < v < 2^value_bits.
        // When min - 1 is not exact in the source type, no value lies between it and min, so
        // `v < min` is the same test.
        const Wide below = Minimum(to) - 1;
        const double below_value = from.m_Name == "f32"
                                       ? static_cast<double>(static_cast<float>(below))
                                       : static_cast<double>(below);
        const bool exact = static_cast<Wide>(below_value) == below;
        auto low = exact ? fn.fcmp(FPred::Ole, v, bits(v.type, below_value))
                         : fn.fcmp(FPred::Olt, v, bits(v.type, static_cast<double>(Minimum(to))));
        const int value_bits = to.Bits() - (to.SignedInt() ? 1 : 0);
        // D51: 2^128 is no f32; every finite f32 lies below it, so the bound is +inf.
        const double top = std::ldexp(1.0, value_bits);
        const bool beyond_f32 =
            from.m_Name == "f32" && top > static_cast<double>(std::numeric_limits<float>::max());
        auto high =
            fn.fcmp(FPred::Oge, v,
                    bits(v.type, beyond_f32 ? std::numeric_limits<double>::infinity() : top));
        auto nan = fn.fcmp(FPred::Uno, v, v);
        auto range = fn.binary(BinOp::Or, low, high);
        auto invalid = fn.binary(BinOp::Or, nan, range);
        guard(invalid, "P0004", span);
        return fn.cast(to.SignedInt() ? CastOp::FPToSI : CastOp::FPToUI, v, target);
    }
    if (from.Floating() && to.Floating()) {
        if (to.m_Name == "f32") {
            guard_finite_range(static_cast<double>(std::numeric_limits<float>::max()));
        }
        return fn.cast(from.Bits() > to.Bits() ? CastOp::FPTrunc : CastOp::FPExt, v, target);
    }
    // Check in the source type before truncation or sign change. A bound is only checked when it
    // lies inside the source range, so it is representable there (no i128: FastISel misses it).
    const bool contained = bound && *bound <= Maximum(to); // [0, bound] fits `to`
    const bool check_low = !contained && Minimum(to) > Minimum(from);
    const bool check_high = !contained && Maximum(to) < Maximum(from);
    if (check_low || check_high) {
        const auto& source_type = v.type;
        const bool sign = from.SignedInt();
        std::optional<Value> invalid;
        if (check_low) {
            invalid = fn.icmp(Pred::Slt, v, fn.integer(source_type, WideDecimal(Minimum(to))));
        }
        if (check_high) {
            auto high = fn.icmp(sign ? Pred::Sgt : Pred::Ugt, v,
                                fn.integer(source_type, WideDecimal(Maximum(to))));
            invalid = invalid ? fn.binary(BinOp::Or, *invalid, high) : high;
        }
        guard(*invalid, "P0004", span);
    }
    if (from.Bits() == to.Bits()) {
        // Same width: signedness is not part of the IR type.
        return v;
    }
    return fn.cast(from.Bits() > to.Bits() ? CastOp::Trunc
                   : from.SignedInt()     ? CastOp::Sext
                                           : CastOp::Zext,
                   v, target);
}
Value Backend::arithmetic(const Expr& e, const Value& x, const Value& y) {
    const auto& t = e.m_Args[0]->m_Type;
    if (t.Simd()) {
        return simd_arithmetic(e, x, y);
    }
    const auto& op = e.m_Text;
    if (t.Floating()) {
        // H7.2: each f16 / bf16 operation runs in f32 and rounds back once (exact for
        // + - * /: 24 >= 2 * 11 + 2); compares are exact in f32.
        const bool half = t.Half();
        const auto left = half ? fn.cast(CastOp::FPExt, x, types.f32()) : x;
        const auto right = half ? fn.cast(CastOp::FPExt, y, types.f32()) : y;
        if (op == "+" || op == "-" || op == "*" || op == "/") {
            auto out = fn.binary(op == "+"   ? BinOp::FAdd
                                 : op == "-" ? BinOp::FSub
                                 : op == "*" ? BinOp::FMul
                                             : BinOp::FDiv,
                                 left, right);
            return half ? fn.cast(CastOp::FPTrunc, out, x.type) : out;
        }
        auto predicate = op == "=="   ? FPred::Oeq
                         : op == "!=" ? FPred::Une
                         : op == "<"  ? FPred::Olt
                         : op == "<=" ? FPred::Ole
                         : op == ">"  ? FPred::Ogt
                                      : FPred::Oge;
        return fn.fcmp(predicate, left, right);
    }
    const bool is_signed = t.SignedInt();
    if (op == "+%" || op == "-%" || op == "*%") {
        // D49: two's-complement wrap = the plain instruction, no overflow check.
        return fn.binary(op == "+%" ? BinOp::Add : op == "-%" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (!is_signed && op == "+") {
        // Expose plain `add` + `icmp ult` so early GVN/SCEV see loop-index arithmetic
        // before overflow checks fold (LLVM SelectionDAG still lowers to `add` + `jc`).
        auto value = fn.binary(BinOp::Add, x, y);
        guard(fn.icmp(Pred::Ult, value, x), "P0001", e.m_Span);
        return value;
    }
    if (!is_signed && op == "-") {
        // Unsigned `x - y` borrows iff `x < y`; exposing plain `sub` after the guard
        // lets GVN/LoopLoadElimination forward `dst[i - 1]` in a register.
        guard(fn.icmp(Pred::Ult, x, y), "P0001", e.m_Span);
        return fn.binary(BinOp::Sub, x, y);
    }
    if (op == "+" || op == "-" || op == "*") {
        auto kind = op == "+"   ? (is_signed ? Overflow::SAdd : Overflow::UAdd)
                    : op == "-" ? (is_signed ? Overflow::SSub : Overflow::USub)
                                : (is_signed ? Overflow::SMul : Overflow::UMul);
        auto pair = fn.overflow(kind, x, y);
        auto value = fn.extract(pair, 0);
        auto overflow = fn.extract(pair, 1);
        guard(overflow, "P0001", e.m_Span);
        return value;
    }
    if (op == "/" || op == "%") {
        auto zero = fn.icmp(Pred::Eq, y, fn.integer(x.type, "0"));
        guard(zero, "P0002", e.m_Span);
        if (is_signed) {
            auto low = fn.icmp(Pred::Eq, x, fn.integer(x.type, WideDecimal(Minimum(t))));
            auto neg = fn.icmp(Pred::Eq, y, fn.integer(x.type, "-1"));
            auto invalid = fn.binary(BinOp::And, low, neg);
            guard(invalid, "P0001", e.m_Span);
        }
        auto kind = op == "/" ? (is_signed ? BinOp::SDiv : BinOp::UDiv)
                              : (is_signed ? BinOp::SRem : BinOp::URem);
        return fn.binary(kind, x, y);
    }
    if (op == "<<" || op == ">>") {
        // D48: guard in the count's own width (no i128 widening). When the operand width fits
        // the count type, one unsigned `count >= bits` also rejects negative signed counts;
        // otherwise every non-negative count is in range and only `count < 0` traps. That
        // second case is signed only: the smallest unsigned count (u8, max 255) holds 128.
        // Invariant: operand width <= 128 and every unsigned count type holds >= 128, so the
        // `else` below is reached for signed counts only (`Slt count, 0` is the right test).
        const auto& count = e.m_Args[1]->m_Type;
        const Wide width = t.Bits();
        // RF2.d.5 (F-040): a constant count in [0, bits) cannot trap: no guard, so
        // `raw >> 60` on a u64 reaches no crux_panic (--deny-panic-from stays quiet).
        const auto& folded = e.m_Args[1]->m_Constant;
        const bool in_range = folded && *folded >= 0 && *folded < width;
        Value invalid;
        if (in_range) {
            // nothing to check
        } else if (width <= Maximum(count)) {
            invalid = fn.icmp(Pred::Uge, y, fn.integer(y.type, std::to_string(t.Bits())));
        } else {
            if (!count.SignedInt()) {
                fail_internal("internal error: unsigned shift count narrower than operand");
                return {};
            }
            invalid = fn.icmp(Pred::Slt, y, fn.integer(y.type, "0"));
        }
        if (!in_range) {
            guard(invalid, "P0003", e.m_Span);
        }
        auto narrowed = count.Bits() == t.Bits()  ? y
                        : count.Bits() > t.Bits() ? fn.cast(CastOp::Trunc, y, x.type)
                                                  : fn.cast(CastOp::Zext, y, x.type);
        auto kind = op == "<<" ? BinOp::Shl : is_signed ? BinOp::AShr : BinOp::LShr;
        return fn.binary(kind, x, narrowed);
    }
    if (op == "&" || op == "|" || op == "^") {
        return fn.binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y);
    }
    auto pred = op == "=="   ? Pred::Eq
                : op == "!=" ? Pred::Ne
                : op == "<"  ? (is_signed ? Pred::Slt : Pred::Ult)
                : op == "<=" ? (is_signed ? Pred::Sle : Pred::Ule)
                : op == ">"  ? (is_signed ? Pred::Sgt : Pred::Ugt)
                             : (is_signed ? Pred::Sge : Pred::Uge);
    return fn.icmp(pred, x, y);
}
std::optional<Value> Backend::byte_operation(const Expr& e) {
    const auto& op = e.m_Text;
    if (op == "bytes_of" || op == "bytes_of_mut") {
        // The view covers the referent's bytes: {&v, size_of(T)}.
        auto data = expression(*e.m_Args[0]);
        auto view = fn.insert(fn.poison(ir(e.m_Type)), data, 0);
        return fn.insert(view, fn.size_of(ir(e.m_CastType)), 1);
    }
    if (op == "uninit_value") {
        return fn.poison(ir(e.m_CastType)); // H2.3c: an SSA Uninit<T> starts as poison
    }
    if (op != "read_from" && op != "zeroed" && op != "c_zeroed" && op != "bitcast" &&
        op != "transmute") {
        return std::nullopt; // not a byte op: no cast_type to lower
    }
    const auto target = ir(e.m_CastType);
    if (op == "read_from") {
        // Bounds-checked unaligned copy (P0006): offset > len || len - offset < size_of(T),
        // compared before subtracting.
        const auto bytes = expression(*e.m_Args[0]);
        const auto at = expression(*e.m_Args[1]);
        const auto length = fn.extract(bytes, 1);
        const auto beyond = fn.icmp(Pred::Ugt, at, length);
        const auto rest = fn.binary(BinOp::Sub, length, at);
        const auto short_tail = fn.icmp(Pred::Ult, rest, fn.size_of(target));
        guard(fn.binary(BinOp::Or, beyond, short_tail), "P0006", e.m_Span);
        const auto start = fn.pointer_offset(fn.extract(bytes, 0), types.i8(), at, true);
        return fn.raw_load(target, start, 1, false);
    }
    if (op == "zeroed" || op == "c_zeroed") {
        auto slot = scratch(e.m_CastType);
        fn.raw_memory("llvm.memset.p0.i64", slot.value(types), fn.integer(types.i8(), "0"),
                      fn.size_of(target));
        return fn.raw_load(target, slot.value(types), 0, false);
    }
    if (op == "bitcast" || op == "transmute") {
        // Through memory: the source's bytes reread as the (equal-sized) target type; align 1
        // because the target may need more alignment than the source slot has.
        const auto& value = *e.m_Args[0];
        auto slot = scratch(value.m_Type);
        if (memory(value.m_Type)) {
            into(value, slot);
        } else {
            fn.store(expression(value), slot);
        }
        consume(value);
        auto result = fn.raw_load(target, slot.value(types), 1, false);
        if (op == "transmute" && e.m_CastType->Pointer()) {
            nonzero(result, e.m_Span); // H2.4a (D587): a direct `T*` target only
        }
        return result;
    }
    return std::nullopt;
}
// D931: whether the target computes `feature`'s instructions itself. Only x86-64 lacks any of
// them at its baseline (aarch64 has frintm / frintp / frintz / frinta and fmadd).
bool Backend::target_native(std::string_view feature) {
    const auto* target = program.m_Build.target;
    if (target && std::string_view(target->arch) != "x86_64") {
        return true;
    }
    auto found = native_features.find(feature);
    if (found == native_features.end()) {
        found = native_features
                    .emplace(std::string(feature), target && program.m_Build.target_feature(feature))
                    .first;
    }
    return found->second;
}
// D931: `llvm.floor` / `ceil` / `trunc` / `round` without SSE4.1 become libm calls, which Linux
// programs do not link. Inline instead: |x| < 2^(p-1) converts to an integer exactly
// (cvttsd2si), sign restored (-0.4 -> -0.0); floor / ceil step one from that, round adds +-1
// when the exact fraction |x| - |t| >= 0.5 (half away from zero); larger, inf and NaN stay.
Value Backend::float_rounding(std::string_view op, const Value& x) {
    const IrType type = x.type;
    const bool vector = type->kind == IrTypeNode::Vector;
    const IrType scalar = vector ? type->element : type;
    const bool f32 = scalar->kind == IrTypeNode::Float;
    const auto call = [&](std::string_view name, const std::vector<Value>& args) {
        return fn.intrinsic_call("llvm." + std::string(name) + "." + intrinsic_suffix(type), type,
                                 args);
    };
    if (target_native("sse4.1")) {
        return call(op, {x});
    }
    const auto constant = [&](double value) {
        const auto c = fn.floating_constant(scalar, FloatingBits(value));
        return vector ? fn.splat(c, type->length) : c;
    };
    const IrType whole = f32 ? types.i32() : types.i64();
    const auto a = call("fabs", {x});
    const auto t = call(
        "copysign",
        {fn.cast(CastOp::SIToFP,
                 fn.cast(CastOp::FPToSI, x, vector ? types.vector(type->length, whole) : whole),
                 type),
         x});
    Value r = t;
    if (op == "floor") {
        r = fn.select(fn.fcmp(FPred::Ogt, t, x), fn.binary(BinOp::FSub, t, constant(1.0)), t);
    } else if (op == "ceil") {
        r = fn.select(fn.fcmp(FPred::Olt, t, x), fn.binary(BinOp::FAdd, t, constant(1.0)), t);
    } else if (op == "round") {
        const auto fraction = fn.binary(BinOp::FSub, a, call("fabs", {t}));
        r = fn.select(fn.fcmp(FPred::Oge, fraction, constant(0.5)),
                      fn.binary(BinOp::FAdd, t, call("copysign", {constant(1.0), x})), t);
    }
    return fn.select(fn.fcmp(FPred::Olt, a, constant(f32 ? 0x1p23 : 0x1p52)), r, x);
}
// D931: `llvm.fma` without the FMA feature becomes a libm `fma` call: call the exact software
// fma member of builtins.a instead (crux_math_fma{f}, runtime/math.cpp), lane by lane.
Value Backend::float_fma(const Value& a, const Value& b, const Value& c) {
    const IrType type = a.type;
    if (target_native("fma")) {
        return fn.intrinsic_call("llvm.fma." + intrinsic_suffix(type), type, {a, b, c});
    }
    const bool vector = type->kind == IrTypeNode::Vector;
    const IrType scalar = vector ? type->element : type;
    const auto& callee =
        module.callee(scalar->kind == IrTypeNode::Float ? "crux_math_fmaf" : "crux_math_fma");
    if (!vector) {
        return fn.call(callee, {a, b, c}).value_or(Value{});
    }
    Value r = fn.poison(type);
    for (uint64_t i = 0; i < type->length; ++i) {
        const auto at = fn.integer(types.i64(), std::to_string(i));
        const auto lane = fn.call(callee, {fn.extract_element(a, at), fn.extract_element(b, at),
                                           fn.extract_element(c, at)});
        if (!lane || has_failure()) {
            return {};
        }
        r = fn.insert_element(r, *lane, at);
    }
    return r;
}
Value Backend::float_method(const Expr& e) {
    // H7.7 (D-H7.10, D920-D923): `float.<op>` on an f32 / f64 receiver.
    const std::string_view op = std::string_view(e.m_Text).substr(std::string_view("float.").size());
    const Type& t = e.m_CastType;
    const IrType it = ir(t);
    const bool f32 = t.m_Name == "f32";
    const std::string suffix = f32 ? "f32" : "f64";
    const auto x = expression(*e.m_Args[0]);
    const auto operand = [&](size_t i) { return expression(*e.m_Args[i]); };
    const auto constant = [&](double value) {
        return fn.floating_constant(
            it, FloatingBits(f32 ? static_cast<double>(static_cast<float>(value)) : value));
    };
    const auto intrinsic = [&](const std::string& name, const std::vector<Value>& args) {
        return fn.intrinsic_call("llvm." + name + "." + suffix, it, args);
    };
    // The vendored LLVM libc symbol (runtime/math.cpp): libm name, `f` suffix for f32.
    const auto runtime = [&](std::string_view name, const std::vector<Value>& args) {
        const auto& callee = module.callee("crux_math_" + std::string(name) + (f32 ? "f" : ""));
        std::vector<Arg> passed(args.begin(), args.end());
        return fn.call(callee, passed).value_or(Value{});
    };
    if (op == "floor" || op == "ceil" || op == "round" || op == "trunc") {
        return float_rounding(op, x);
    }
    if (op == "sqrt" || op == "abs") {
        return intrinsic(op == "abs" ? "fabs" : "sqrt", {x});
    }
    if (op == "copysign") {
        return intrinsic("copysign", {x, operand(1)});
    }
    if (op == "round_ties_even") {
        // Inline, no `roundeven` libcall (UCRT lacks it; x86-64 v1 has no roundsd):
        // |x| < 2^p-1 -> (|x| + 2^p-1) - 2^p-1 rounds ties to even exactly; sign restored (-0.4 ->
        // -0.0); larger, inf and NaN are already integral.
        const auto a = intrinsic("fabs", {x});
        const auto big = constant(f32 ? 0x1p23 : 0x1p52);
        const auto rounded = fn.binary(BinOp::FSub, fn.binary(BinOp::FAdd, a, big), big);
        return fn.select(fn.fcmp(FPred::Olt, a, big), intrinsic("copysign", {rounded, x}), x);
    }
    if (op == "mul_add") {
        const auto b = operand(1);
        return float_fma(x, b, operand(2));
    }
    if (op == "fract") {
        return fn.binary(BinOp::FSub, x, float_rounding("trunc", x)); // exact (Rust fract)
    }
    if (op == "signum") {
        // NaN stays NaN, else +-1 by the sign bit (Rust signum: -0.0 -> -1.0).
        return fn.select(fn.fcmp(FPred::Uno, x, x), x, intrinsic("copysign", {constant(1.0), x}));
    }
    if (op == "clamp") {
        // D922 overruled (H7.7f, Rust f64::clamp): `!(lo <= hi)` (lo > hi or a NaN bound)
        // panics P0011; then `x < lo ? lo : x > hi ? hi : x`, NaN x stays NaN.
        const auto lo = operand(1);
        const auto hi = operand(2);
        guard(fn.binary(BinOp::Xor, fn.fcmp(FPred::Ole, lo, hi), fn.boolean(true)), "P0011.clamp",
              e.m_Span);
        const auto upper = fn.select(fn.fcmp(FPred::Ogt, x, hi), hi, x);
        return fn.select(fn.fcmp(FPred::Olt, x, lo), lo, upper);
    }
    if (op == "to_radians" || op == "to_degrees") {
        // One rounding of the exact product by the CR constant (Rust: x * (PI / 180)).
        constexpr double pi_over_180 = 0.017453292519943295;
        constexpr double d180_over_pi = 57.29577951308232;
        return fn.binary(BinOp::FMul, x, constant(op == "to_radians" ? pi_over_180 : d180_over_pi));
    }
    static const std::map<std::string, std::string, std::less<>> libm{
        {"cbrt", "cbrt"},   {"exp", "exp"},     {"exp2", "exp2"},   {"exp_m1", "expm1"},
        {"ln", "log"},      {"log2", "log2"},   {"log10", "log10"}, {"ln_1p", "log1p"},
        {"sin", "sin"},     {"cos", "cos"},     {"tan", "tan"},     {"asin", "asin"},
        {"acos", "acos"},   {"atan", "atan"},   {"sinh", "sinh"},   {"cosh", "cosh"},
        {"tanh", "tanh"},   {"asinh", "asinh"}, {"acosh", "acosh"}, {"atanh", "atanh"},
        {"hypot", "hypot"}, {"powf", "pow"},    {"atan2", "atan2"},
    };
    if (const auto found = libm.find(op); found != libm.end()) {
        if (e.m_Args.size() == 2) {
            return runtime(found->second, {x, operand(1)});
        }
        return runtime(found->second, {x});
    }
    if (op == "powi") {
        // `powi` = CR pow (not llvm.powi): n -> T (exact for f64; f32 exact for |n| <= 2^24).
        return runtime("pow", {x, fn.cast(CastOp::SIToFP, operand(1), it)});
    }
    fail_internal("internal error: unknown float method " + std::string(op));
    return {};
}
// `x.sin_cos()`: crux_math_sincos{f}(x, &out.0, &out.1) straight into the destination tuple.
void Backend::float_sin_cos(const Expr& e, const Addr& dest) {
    const bool f32 = e.m_CastType->m_Name == "f32";
    const auto x = expression(*e.m_Args[0]);
    const auto& callee = module.callee(f32 ? "crux_math_sincosf" : "crux_math_sincos");
    const auto sin_out = fn.field(dest, 0).value(types);
    const auto cos_out = fn.field(dest, 1).value(types);
    fn.call(callee, {x, sin_out, cos_out});
}
Value Backend::int_method(const Expr& e) {
    const std::string_view op = std::string_view(e.m_Text).substr(std::string_view("int.").size());
    const Type& t = e.m_CastType;
    const IrType it = ir(t);
    const unsigned width = static_cast<unsigned>(t.Bits());
    const auto unary = [&](const char* name, const Value& x) {
        const auto& callee =
            module.intrinsic({std::string("llvm.") + name + "." + it.text(), it, {it}, {{}}, {}});
        return fn.call(callee, {x}).value_or(Value{});
    };
    const auto zeros = [&](const char* name, const Value& x) {
        // `is_zero_poison` false: the bit width for zero (spec rule 6).
        const auto& callee = module.intrinsic(
            {std::string("llvm.") + name + "." + it.text(), it, {it, types.i1()}, {{}, {}}, {}});
        return fn.call(callee, {x, fn.boolean(false)}).value_or(Value{});
    };
    // bswap needs whole 16-bit multiples: one byte swaps to itself.
    const auto swap = [&](const Value& x) { return width == 8 ? x : unary("bswap", x); };
    const auto to_u32 = [&](const Value& x) {
        return width == 32  ? x
               : width < 32 ? fn.cast(CastOp::Zext, x, types.i32())
                            : fn.cast(CastOp::Trunc, x, types.i32());
    };
    if (op.starts_with("from_") && op.ends_with("_bytes")) {
        // The array's bytes reread as T (little-endian targets: ne = le).
        const auto& bytes = *e.m_Args[0];
        auto slot = scratch(bytes.m_Type);
        if (memory(bytes.m_Type)) {
            into(bytes, slot);
        } else {
            fn.store(expression(bytes), slot);
        }
        consume(bytes);
        const auto value = fn.raw_load(it, slot.value(types), 1, false);
        return op == "from_be_bytes" ? swap(value) : value;
    }
    const auto x = expression(*e.m_Args[0]);
    if (op.starts_with("to_") && op.ends_with("_bytes")) {
        auto slot = scratch(t);
        fn.store(op == "to_be_bytes" ? swap(x) : x, slot);
        return fn.raw_load(ir(e.m_Type), slot.value(types), 1, false);
    }
    if (op == "count_ones" || op == "count_zeros") {
        const auto ones = unary("ctpop", x);
        return to_u32(op == "count_ones"
                          ? ones
                          : fn.binary(BinOp::Sub, fn.integer(it, std::to_string(width)), ones));
    }
    if (op == "leading_zeros" || op == "trailing_zeros") {
        return to_u32(zeros(op == "leading_zeros" ? "ctlz" : "cttz", x));
    }
    if (op == "rotate_left" || op == "rotate_right") {
        // fshl / fshr take the count modulo the width (n is u32, the width a power of two).
        auto n = expression(*e.m_Args[1]);
        n = width == 32  ? n
            : width < 32 ? fn.cast(CastOp::Trunc, n, it)
                         : fn.cast(CastOp::Zext, n, it);
        const auto& callee = module.intrinsic(
            {std::string(op == "rotate_left" ? "llvm.fshl." : "llvm.fshr.") + it.text(),
             it,
             {it, it, it},
             {{}, {}, {}},
             {}});
        return fn.call(callee, {x, x, n}).value_or(Value{});
    }
    if (op == "swap_bytes" || op == "to_be" || op == "from_be") {
        return swap(x);
    }
    if (op == "to_le" || op == "from_le") {
        return x;
    }
    if (op == "reverse_bits") {
        return unary("bitreverse", x);
    }
    if (op == "is_power_of_two") {
        return fn.icmp(Pred::Eq, unary("ctpop", x), fn.integer(it, "1"));
    }
    // next_power_of_two: 1 for x <= 1, else 1 << (width - ctlz(x - 1)); P0001 when that
    // shift is the full width (the power does not fit). The unselected shl may be poison.
    const auto one = fn.integer(it, "1");
    const auto small = fn.icmp(Pred::Ule, x, one);
    const auto lz = zeros("ctlz", fn.binary(BinOp::Sub, x, one));
    const auto zero = fn.integer(it, "0");
    guard(fn.binary(BinOp::And, fn.icmp(Pred::Eq, lz, zero),
                    fn.icmp(Pred::Ne, small, fn.boolean(true))),
          "P0001", e.m_Span);
    const auto shift = fn.binary(BinOp::Sub, fn.integer(it, std::to_string(width)), lz);
    return fn.select(small, one, fn.binary(BinOp::Shl, one, shift));
}
} // namespace Agni::lowering
