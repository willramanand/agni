// H7.3 `Simd<T, N>` lowering (spec 5 SIMD and numeric hardware, history.md#simd Lane semantics): a
// Simd value is an SSA `<N x T>`; lane-wise operators keep the scalar rules per lane, and
// integer checks OR-reduce their i1 lanes into one guard. f16 / bf16 lanes compute in f32 and
// round once per operation, like the scalars (H7.2).
#include "lowering/backend.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::lowering {
namespace {
bool half_lanes(const Type& t) {
    return t.m_Element->Half();
}
} // namespace

// `<N x T>` with every lane the integer `digits` (a scalar integer for a scalar `type`).
Value Backend::lane_integer(IrType type, const std::string& digits) {
    if (type->kind != IrTypeNode::Vector) {
        return fn.integer(type, digits);
    }
    return fn.splat(fn.integer(type->element, digits), type->length);
}
// One i1: some lane of the `<N x i1>` mask is set.
Value Backend::any_lane(const Value& mask) {
    return fn.intrinsic_call("llvm.vector.reduce.or." + intrinsic_suffix(mask.type), types.i1(),
                             {mask});
}
// f16 / bf16 lanes widen to `<N x float>` for an operation; other lanes stay.
Value Backend::lanes_wide(const Value& v, const Type& t) {
    return half_lanes(t) ? fn.cast(CastOp::FPExt, v, types.vector(t.m_Length, types.f32())) : v;
}
Value Backend::lanes_narrow(const Value& v, const Type& t) {
    return half_lanes(t) ? fn.cast(CastOp::FPTrunc, v, ir(t)) : v;
}
// `llvm.<name>.<vN T>(args..)`: the overload of the first argument's type.
Value Backend::lane_intrinsic(const std::string& name, const std::vector<Value>& arguments) {
    return fn.intrinsic_call("llvm." + name + "." + intrinsic_suffix(arguments[0].type),
                             arguments[0].type, arguments);
}

Value Backend::simd_arithmetic(const Expr& e, const Value& x, const Value& y) {
    const auto& t = e.m_Args[0]->m_Type;
    const Type& lane = *t.m_Element;
    const auto& op = e.m_Text;
    if (lane.Floating()) {
        const auto left = lanes_wide(x, t), right = lanes_wide(y, t);
        const auto kind = op == "+"   ? BinOp::FAdd
                          : op == "-" ? BinOp::FSub
                          : op == "*" ? BinOp::FMul
                                      : BinOp::FDiv;
        return lanes_narrow(fn.binary(kind, left, right), t);
    }
    const bool is_signed = lane.SignedInt();
    if (op == "+%" || op == "-%" || op == "*%") {
        return fn.binary(op == "+%" ? BinOp::Add : op == "-%" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (op == "+" || op == "-" || op == "*") {
        const auto kind = op == "+"   ? (is_signed ? Overflow::SAdd : Overflow::UAdd)
                          : op == "-" ? (is_signed ? Overflow::SSub : Overflow::USub)
                                      : (is_signed ? Overflow::SMul : Overflow::UMul);
        const auto pair = fn.overflow(kind, x, y);
        guard(any_lane(fn.extract(pair, 1)), "P0001", e.m_Span);
        return fn.extract(pair, 0);
    }
    if (op == "/" || op == "%") {
        guard(any_lane(fn.icmp(Pred::Eq, y, lane_integer(y.type, "0"))), "P0002", e.m_Span);
        if (is_signed) {
            const auto low = fn.icmp(Pred::Eq, x, lane_integer(x.type, WideDecimal(Minimum(lane))));
            const auto neg = fn.icmp(Pred::Eq, y, lane_integer(y.type, "-1"));
            guard(any_lane(fn.binary(BinOp::And, low, neg)), "P0001", e.m_Span);
        }
        const auto kind = op == "/" ? (is_signed ? BinOp::SDiv : BinOp::UDiv)
                                    : (is_signed ? BinOp::SRem : BinOp::URem);
        return fn.binary(kind, x, y);
    }
    if (op == "<<" || op == ">>") {
        // Count lanes have the operand's width: one unsigned `count >= bits` also rejects
        // negative signed counts (D48).
        const auto invalid =
            fn.icmp(Pred::Uge, y, lane_integer(y.type, std::to_string(lane.Bits())));
        guard(any_lane(invalid), "P0003", e.m_Span);
        const auto kind = op == "<<" ? BinOp::Shl : is_signed ? BinOp::AShr : BinOp::LShr;
        return fn.binary(kind, x, y);
    }
    return fn.binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y);
}

Value Backend::simd_unary(const Expr& e, const Value& a) {
    const Type& lane = *e.m_Type.m_Element;
    if (e.m_Text == "~") {
        return fn.binary(BinOp::Xor, a, lane_integer(a.type, "-1"));
    }
    if (e.m_Text == "-%") {
        return fn.binary(BinOp::Sub, lane_integer(a.type, "0"), a);
    }
    if (lane.Floating()) {
        return fn.fneg(a);
    }
    Expr subtract;
    subtract.m_Text = "-";
    subtract.m_Span = e.m_Span;
    auto operand = MakeExpr();
    operand->m_Type = e.m_Type;
    subtract.m_Args.push_back(std::move(operand));
    return simd_arithmetic(subtract, lane_integer(a.type, "0"), a);
}

// `[a, b, c, d]` with an expected Simd type: one insertelement per lane.
Value Backend::simd_literal(const Expr& e) {
    auto vector = fn.poison(ir(e.m_Type));
    for (size_t i = 0; i < e.m_Args.size(); ++i) {
        vector = fn.insert_element(vector, expression(*e.m_Args[i]),
                                   fn.integer(types.i64(), std::to_string(i)));
    }
    for (const auto& arg : e.m_Args) {
        consume(*arg);
    }
    return vector;
}

// `v.to_array()` into an array place: lane i to element i (the array has no tail padding).
void Backend::simd_to_array(const Expr& e, const Addr& dest) {
    const auto v = expression(*e.m_Args[0]);
    for (uint64_t i = 0; i < e.m_CastType->m_Length; ++i) {
        const auto index = fn.integer(types.i64(), std::to_string(i));
        fn.store(fn.extract_element(v, index), fn.element(dest, index, true));
    }
}

// Sequential `acc = op(acc, lane i)` over every lane: ordered float sums (each step rounds,
// f16 / bf16 in f32), min / max by minimumNumber (D-H7.4) and checked i128 sums.
Value Backend::lane_fold(const Expr& e, const Value& v, const std::string& op) {
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    const auto at = [&](uint64_t i) {
        return fn.extract_element(v, fn.integer(types.i64(), std::to_string(i)));
    };
    auto acc = at(0);
    for (uint64_t i = 1; i < t.m_Length; ++i) {
        const auto next = at(i);
        if (lane.Floating()) {
            const bool half = lane.Half();
            const auto a = half ? fn.cast(CastOp::FPExt, acc, types.f32()) : acc;
            const auto b = half ? fn.cast(CastOp::FPExt, next, types.f32()) : next;
            const auto r = op == "add"
                               ? fn.binary(BinOp::FAdd, a, b)
                               : lane_intrinsic(op == "min" ? "minimumnum" : "maximumnum", {a, b});
            acc = half ? fn.cast(CastOp::FPTrunc, r, acc.type) : r;
        } else {
            const auto pair =
                fn.overflow(lane.SignedInt() ? Overflow::SAdd : Overflow::UAdd, acc, next);
            guard(fn.extract(pair, 1), "P0001", e.m_Span);
            acc = fn.extract(pair, 0);
        }
    }
    return acc;
}

// Checked integer `reduce_add`: lanes widened to twice their width (exact for N <= 64), one
// wrapping reduce, then one range check (history.md#simd Lane semantics); i128 lanes add in order.
Value Backend::checked_reduce_add(const Expr& e, const Value& v) {
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    if (lane.Bits() >= 128) {
        return lane_fold(e, v, "add");
    }
    const auto wide_lane = types.integer(static_cast<unsigned>(2 * lane.Bits()));
    const auto wide = fn.cast(lane.SignedInt() ? CastOp::Sext : CastOp::Zext, v,
                              types.vector(t.m_Length, wide_lane));
    const auto sum = fn.intrinsic_call("llvm.vector.reduce.add." + intrinsic_suffix(wide.type),
                                       wide_lane, {wide});
    const auto high = fn.icmp(lane.SignedInt() ? Pred::Sgt : Pred::Ugt, sum,
                              fn.integer(wide_lane, WideDecimal(Maximum(lane))));
    Value bad = high;
    if (lane.SignedInt()) {
        const auto low = fn.icmp(Pred::Slt, sum, fn.integer(wide_lane, WideDecimal(Minimum(lane))));
        bad = fn.binary(BinOp::Or, high, low);
    }
    guard(bad, "P0001", e.m_Span);
    return fn.cast(CastOp::Trunc, sum, ir(lane));
}

// `X.load(xs, i)` (`stored` null) / `v.store(ys, i)`: lanes xs[i .. i + N] at the lane
// alignment (unaligned for the vector); `i > len` or `len - i < N` panics P0006 first.
Value Backend::simd_memory(const Expr& e, const Value* stored) {
    const Type& t = e.m_CastType;
    const size_t first = stored ? 1 : 0;
    const auto view = expression(*e.m_Args[first]);
    const auto index = expression(*e.m_Args[first + 1]);
    const auto data = fn.extract(view, 0);
    const auto length = fn.extract(view, 1);
    const auto past = fn.icmp(Pred::Ugt, index, length);
    const auto room = fn.binary(BinOp::Sub, length, index);
    const auto short_ = fn.icmp(Pred::Ult, room, fn.integer(types.i64(), std::to_string(t.m_Length)));
    guard(fn.binary(BinOp::Or, past, short_), "P0006", e.m_Span);
    const auto lane = ir(*t.m_Element);
    const auto at = fn.pointer_offset(data, lane, index, true);
    const auto align = static_cast<unsigned>(types.alloc_size(lane));
    if (stored) {
        fn.raw_store(*stored, at, align, false);
        return *stored;
    }
    return fn.raw_load(ir(t), at, align, false);
}

Value Backend::simd_method(const Expr& e) {
    const std::string_view op = std::string_view(e.m_Text).substr(std::string_view("simd.").size());
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    const bool is_signed = lane.SignedInt();
    if (op == "splat") {
        return fn.splat(expression(*e.m_Args[0]), t.m_Length);
    }
    if (op == "from_array") {
        // Lane i = element i (history.md#simd Lane semantics); O2 merges the loads.
        const auto from = view(*e.m_Args[0]);
        auto vector = fn.poison(ir(t));
        for (uint64_t i = 0; i < t.m_Length; ++i) {
            const auto index = fn.integer(types.i64(), std::to_string(i));
            vector = fn.insert_element(vector, fn.load(fn.element(from, index, true)), index);
        }
        consume(*e.m_Args[0]);
        return vector;
    }
    if (op == "load") {
        return simd_memory(e, nullptr);
    }
    if (op == "shuffle") {
        const auto a = expression(*e.m_Args[0]);
        const auto b = e.m_Args.size() == 3 ? expression(*e.m_Args[1]) : a;
        std::vector<uint32_t> mask;
        for (const auto& index : e.m_Args.back()->m_Args) {
            mask.push_back(static_cast<uint32_t>(*index->m_Constant));
        }
        return fn.shuffle(a, b, mask);
    }
    const auto v = expression(*e.m_Args[0]);
    if (lane.Floating() && e.m_Args.size() <= 2 && simd_lane_math_op(op)) {
        return simd_lane_math(e, op, v);
    }
    if (op == "store") {
        simd_memory(e, &v);
        return Value{}; // `store` is void
    }
    if (op == "select") {
        // D897: the mask lane's sign bit picks a.
        const auto truth = fn.icmp(Pred::Slt, v, lane_integer(v.type, "0"));
        const auto a = expression(*e.m_Args[1]);
        const auto b = expression(*e.m_Args[2]);
        return fn.select(truth, a, b);
    }
    if (op == "any" || op == "all") {
        const auto truth = fn.icmp(Pred::Slt, v, lane_integer(v.type, "0"));
        return fn.intrinsic_call(std::string("llvm.vector.reduce.") +
                                     (op == "any" ? "or." : "and.") + intrinsic_suffix(truth.type),
                                 types.i1(), {truth});
    }
    if (op.starts_with("lanes_")) {
        const auto o = expression(*e.m_Args[1]);
        const auto cmp = op.substr(std::string_view("lanes_").size());
        Value truth;
        if (lane.Floating()) {
            const auto pred = cmp == "eq"   ? FPred::Oeq
                              : cmp == "ne" ? FPred::Une
                              : cmp == "lt" ? FPred::Olt
                              : cmp == "le" ? FPred::Ole
                              : cmp == "gt" ? FPred::Ogt
                                            : FPred::Oge;
            truth = fn.fcmp(pred, lanes_wide(v, t), lanes_wide(o, t));
        } else {
            const auto pred = cmp == "eq"   ? Pred::Eq
                              : cmp == "ne" ? Pred::Ne
                              : cmp == "lt" ? (is_signed ? Pred::Slt : Pred::Ult)
                              : cmp == "le" ? (is_signed ? Pred::Sle : Pred::Ule)
                              : cmp == "gt" ? (is_signed ? Pred::Sgt : Pred::Ugt)
                                            : (is_signed ? Pred::Sge : Pred::Uge);
            truth = fn.icmp(pred, v, o);
        }
        return fn.cast(CastOp::Sext, truth, ir(e.m_Type)); // D898: all ones / zero
    }
    if (op == "min" || op == "max") {
        const auto o = expression(*e.m_Args[1]);
        if (lane.Floating()) {
            return lanes_narrow(lane_intrinsic(op == "min" ? "minimumnum" : "maximumnum",
                                               {lanes_wide(v, t), lanes_wide(o, t)}),
                                t);
        }
        const std::string name = std::string(is_signed ? "s" : "u") + std::string(op);
        return lane_intrinsic(name, {v, o});
    }
    if (op == "abs") {
        if (lane.Floating()) {
            return fn.intrinsic_call("llvm.fabs." + intrinsic_suffix(v.type), v.type, {v});
        }
        // Scalar rule per lane: |MIN| does not fit (P0001).
        guard(any_lane(fn.icmp(Pred::Eq, v, lane_integer(v.type, WideDecimal(Minimum(lane))))), "P0001",
              e.m_Span);
        return fn.intrinsic_call("llvm.abs." + intrinsic_suffix(v.type), v.type,
                                 {v, fn.boolean(false)});
    }
    if (op == "sqrt") {
        return lanes_narrow(lane_intrinsic("sqrt", {lanes_wide(v, t)}), t);
    }
    if (op == "floor" || op == "ceil" || op == "round" || op == "trunc") {
        // `round` = half away from zero; f16 / bf16 lanes are exact through f32; no libm call
        // below SSE4.1 (D931).
        return lanes_narrow(float_rounding(op, lanes_wide(v, t)), t);
    }
    if (op == "mul_add") {
        const auto b = expression(*e.m_Args[1]);
        const auto c = expression(*e.m_Args[2]);
        if (lane.Half()) {
            // D-H7.5: through f64 (the product is exact, 53 >= 2p + 2).
            const auto f64s = types.vector(t.m_Length, types.f64());
            const auto r =
                float_fma(fn.cast(CastOp::FPExt, v, f64s), fn.cast(CastOp::FPExt, b, f64s),
                          fn.cast(CastOp::FPExt, c, f64s));
            return fn.cast(CastOp::FPTrunc, r, ir(t));
        }
        return float_fma(v, b, c);
    }
    if (op == "reduce_add") {
        if (lane.Floating()) {
            if (lane.Half()) {
                return lane_fold(e, v, "add");
            }
            // Ordered: start -0.0, no reassoc -> sequential (history.md#simd Lane semantics).
            const auto start = fn.floating_constant(ir(lane), FloatingBits(-0.0));
            return fn.intrinsic_call("llvm.vector.reduce.fadd." + intrinsic_suffix(v.type),
                                     ir(lane), {start, v});
        }
        return checked_reduce_add(e, v);
    }
    if (op == "reduce_min" || op == "reduce_max") {
        if (lane.Floating()) {
            return lane_fold(e, v, op == "reduce_min" ? "min" : "max");
        }
        const std::string name = std::string("llvm.vector.reduce.") + (is_signed ? "s" : "u") +
                                 (op == "reduce_min" ? "min." : "max.") + intrinsic_suffix(v.type);
        return fn.intrinsic_call(name, ir(lane), {v});
    }
    if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor") {
        return fn.intrinsic_call("llvm.vector." + std::string(op.substr(0, 6)) + "." +
                                     std::string(op.substr(7)) + "." + intrinsic_suffix(v.type),
                                 ir(lane), {v});
    }
    fail_internal("internal error: unknown Simd method " + e.m_Text);
    return {};
}
} // namespace Agni::lowering
