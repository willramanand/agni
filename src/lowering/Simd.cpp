// H7.3 `Simd<T, N>` lowering (spec 5 SIMD and numeric hardware, history.md#simd Lane semantics): a
// Simd value is an SSA `<N x T>`; lane-wise operators keep the scalar rules per lane, and
// integer checks OR-reduce their i1 lanes into one guard. f16 / bf16 lanes compute in f32 and
// round once per operation, like the scalars (H7.2).
#include "lowering/Backend.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
auto HalfLanes(const Type& t) -> bool
{
    return t.m_Element->Half();
}
} // namespace

// `<N x T>` with every lane the integer `digits` (a scalar integer for a scalar `type`).
auto Backend::LaneInteger(class IrType type, const std::string& digits) -> Value
{
    if (type->m_Kind != IrTypeNode::Kind::Vector)
    {
        return m_Fn.Integer(type, digits);
    }
    return m_Fn.Splat(m_Fn.Integer(type->m_Element, digits), type->m_Length);
}
// One i1: some lane of the `<N x i1>` mask is set.
auto Backend::AnyLane(const Value& mask) -> Value
{
    return m_Fn.IntrinsicCall("llvm.vector.reduce.or." + IntrinsicSuffix(mask.m_Type), m_Types.I1(), {mask});
}
// f16 / bf16 lanes widen to `<N x float>` for an operation; other lanes stay.
auto Backend::LanesWide(const Value& v, const Type& t) -> Value
{
    return HalfLanes(t) ? m_Fn.Cast(CastOp::FPExt, v, m_Types.Vector(t.m_Length, m_Types.F32())) : v;
}
auto Backend::LanesNarrow(const Value& v, const Type& t) -> Value
{
    return HalfLanes(t) ? m_Fn.Cast(CastOp::FPTrunc, v, Ir(t)) : v;
}
// `llvm.<name>.<vN T>(args..)`: the overload of the first argument's type.
auto Backend::LaneIntrinsic(const std::string& name, const std::vector<Value>& arguments) -> Value
{
    return m_Fn.IntrinsicCall("llvm." + name + "." + IntrinsicSuffix(arguments[0].m_Type), arguments[0].m_Type,
                              arguments);
}

auto Backend::SimdArithmetic(const Expr& e, const Value& x, const Value& y) -> Value
{
    const auto& t = e.m_Args[0]->m_Type;
    const Type& lane = *t.m_Element;
    const auto& op = e.m_Text;
    if (lane.Floating())
    {
        const auto k_Left = LanesWide(x, t);
        const auto k_Right = LanesWide(y, t);
        const auto k_Kind = op == "+" ? BinOp::FAdd : op == "-" ? BinOp::FSub : op == "*" ? BinOp::FMul : BinOp::FDiv;
        return LanesNarrow(m_Fn.Binary(k_Kind, k_Left, k_Right), t);
    }
    const bool k_IsSigned = lane.SignedInt();
    if (op == "+%" || op == "-%" || op == "*%")
    {
        return m_Fn.Binary(op == "+%" ? BinOp::Add : op == "-%" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (op == "+" || op == "-" || op == "*")
    {
        const auto k_Kind = op == "+"   ? (k_IsSigned ? Overflow::SAdd : Overflow::UAdd)
                            : op == "-" ? (k_IsSigned ? Overflow::SSub : Overflow::USub)
                                        : (k_IsSigned ? Overflow::SMul : Overflow::UMul);
        const auto k_Pair = m_Fn.Overflow(k_Kind, x, y);
        Guard(AnyLane(m_Fn.Extract(k_Pair, 1)), "P0001", e.m_Span);
        return m_Fn.Extract(k_Pair, 0);
    }
    if (op == "/" || op == "%")
    {
        Guard(AnyLane(m_Fn.Icmp(Pred::Eq, y, LaneInteger(y.m_Type, "0"))), "P0002", e.m_Span);
        if (k_IsSigned)
        {
            const auto k_Low = m_Fn.Icmp(Pred::Eq, x, LaneInteger(x.m_Type, WideDecimal(Minimum(lane))));
            const auto k_Neg = m_Fn.Icmp(Pred::Eq, y, LaneInteger(y.m_Type, "-1"));
            Guard(AnyLane(m_Fn.Binary(BinOp::And, k_Low, k_Neg)), "P0001", e.m_Span);
        }
        const auto k_Kind =
            op == "/" ? (k_IsSigned ? BinOp::SDiv : BinOp::UDiv) : (k_IsSigned ? BinOp::SRem : BinOp::URem);
        return m_Fn.Binary(k_Kind, x, y);
    }
    if (op == "<<" || op == ">>")
    {
        // Count lanes have the operand's width: one unsigned `count >= bits` also rejects
        // negative signed counts (D48).
        const auto k_Invalid = m_Fn.Icmp(Pred::Uge, y, LaneInteger(y.m_Type, std::to_string(lane.Bits())));
        Guard(AnyLane(k_Invalid), "P0003", e.m_Span);
        const auto k_Kind = op == "<<" ? BinOp::Shl : k_IsSigned ? BinOp::AShr : BinOp::LShr;
        return m_Fn.Binary(k_Kind, x, y);
    }
    return m_Fn.Binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y);
}

auto Backend::SimdUnary(const Expr& e, const Value& a) -> Value
{
    const Type& lane = *e.m_Type.m_Element;
    if (e.m_Text == "~")
    {
        return m_Fn.Binary(BinOp::Xor, a, LaneInteger(a.m_Type, "-1"));
    }
    if (e.m_Text == "-%")
    {
        return m_Fn.Binary(BinOp::Sub, LaneInteger(a.m_Type, "0"), a);
    }
    if (lane.Floating())
    {
        return m_Fn.Fneg(a);
    }
    Expr subtract;
    subtract.m_Text = "-";
    subtract.m_Span = e.m_Span;
    auto operand = MakeExpr();
    operand->m_Type = e.m_Type;
    subtract.m_Args.push_back(std::move(operand));
    return SimdArithmetic(subtract, LaneInteger(a.m_Type, "0"), a);
}

// `[a, b, c, d]` with an expected Simd type: one insertelement per lane.
auto Backend::SimdLiteral(const Expr& e) -> Value
{
    auto vector = m_Fn.Poison(Ir(e.m_Type));
    for (size_t i = 0; i < e.m_Args.size(); ++i)
    {
        vector = m_Fn.InsertElement(vector, Expression(*e.m_Args[i]), m_Fn.Integer(m_Types.I64(), std::to_string(i)));
    }
    for (const auto& arg : e.m_Args)
    {
        Consume(*arg);
    }
    return vector;
}

// `v.to_array()` into an array place: lane i to element i (the array has no tail padding).
void Backend::SimdToArray(const Expr& e, const Addr& dest)
{
    const auto k_V = Expression(*e.m_Args[0]);
    for (uint64_t i = 0; i < e.m_CastType->m_Length; ++i)
    {
        const auto k_Index = m_Fn.Integer(m_Types.I64(), std::to_string(i));
        m_Fn.Store(m_Fn.ExtractElement(k_V, k_Index), m_Fn.Element(dest, k_Index, true));
    }
}

// Sequential `acc = op(acc, lane i)` over every lane: ordered float sums (each step rounds,
// f16 / bf16 in f32), min / max by minimumNumber (D-H7.4) and checked i128 sums.
auto Backend::LaneFold(const Expr& e, const Value& v, const std::string& op) -> Value
{
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    const auto k_At = [&](uint64_t i)
    {
        return m_Fn.ExtractElement(v, m_Fn.Integer(m_Types.I64(), std::to_string(i)));
    };
    auto acc = k_At(0);
    for (uint64_t i = 1; i < t.m_Length; ++i)
    {
        const auto k_Next = k_At(i);
        if (lane.Floating())
        {
            const bool k_Half = lane.Half();
            const auto k_A = k_Half ? m_Fn.Cast(CastOp::FPExt, acc, m_Types.F32()) : acc;
            const auto k_B = k_Half ? m_Fn.Cast(CastOp::FPExt, k_Next, m_Types.F32()) : k_Next;
            const auto k_R = op == "add" ? m_Fn.Binary(BinOp::FAdd, k_A, k_B)
                                         : LaneIntrinsic(op == "min" ? "minimumnum" : "maximumnum", {k_A, k_B});
            acc = k_Half ? m_Fn.Cast(CastOp::FPTrunc, k_R, acc.m_Type) : k_R;
        }
        else
        {
            const auto k_Pair = m_Fn.Overflow(lane.SignedInt() ? Overflow::SAdd : Overflow::UAdd, acc, k_Next);
            Guard(m_Fn.Extract(k_Pair, 1), "P0001", e.m_Span);
            acc = m_Fn.Extract(k_Pair, 0);
        }
    }
    return acc;
}

// Checked integer `reduce_add`: lanes widened to twice their width (exact for N <= 64), one
// wrapping reduce, then one range check (history.md#simd Lane semantics); i128 lanes add in order.
auto Backend::CheckedReduceAdd(const Expr& e, const Value& v) -> Value
{
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    if (lane.Bits() >= 128)
    {
        return LaneFold(e, v, "add");
    }
    const auto k_WideLane = m_Types.Integer(static_cast<unsigned>(2 * lane.Bits()));
    const auto k_Wide =
        m_Fn.Cast(lane.SignedInt() ? CastOp::Sext : CastOp::Zext, v, m_Types.Vector(t.m_Length, k_WideLane));
    const auto k_Sum =
        m_Fn.IntrinsicCall("llvm.vector.reduce.add." + IntrinsicSuffix(k_Wide.m_Type), k_WideLane, {k_Wide});
    const auto k_High = m_Fn.Icmp(lane.SignedInt() ? Pred::Sgt : Pred::Ugt, k_Sum,
                                  m_Fn.Integer(k_WideLane, WideDecimal(Maximum(lane))));
    Value bad = k_High;
    if (lane.SignedInt())
    {
        const auto k_Low = m_Fn.Icmp(Pred::Slt, k_Sum, m_Fn.Integer(k_WideLane, WideDecimal(Minimum(lane))));
        bad = m_Fn.Binary(BinOp::Or, k_High, k_Low);
    }
    Guard(bad, "P0001", e.m_Span);
    return m_Fn.Cast(CastOp::Trunc, k_Sum, Ir(lane));
}

// `X.load(xs, i)` (`stored` null) / `v.store(ys, i)`: lanes xs[i .. i + N] at the lane
// alignment (unaligned for the vector); `i > len` or `len - i < N` panics P0006 first.
auto Backend::SimdMemory(const Expr& e, const Value* stored) -> Value
{
    const Type& t = e.m_CastType;
    const size_t k_First = stored ? 1 : 0;
    const auto k_View = Expression(*e.m_Args[k_First]);
    const auto k_Index = Expression(*e.m_Args[k_First + 1]);
    const auto k_Data = m_Fn.Extract(k_View, 0);
    const auto k_Length = m_Fn.Extract(k_View, 1);
    const auto k_Past = m_Fn.Icmp(Pred::Ugt, k_Index, k_Length);
    const auto k_Room = m_Fn.Binary(BinOp::Sub, k_Length, k_Index);
    const auto k_Short = m_Fn.Icmp(Pred::Ult, k_Room, m_Fn.Integer(m_Types.I64(), std::to_string(t.m_Length)));
    Guard(m_Fn.Binary(BinOp::Or, k_Past, k_Short), "P0006", e.m_Span);
    const auto k_Lane = Ir(*t.m_Element);
    const auto k_At = m_Fn.PointerOffset(k_Data, k_Lane, k_Index, true);
    const auto k_Align = static_cast<unsigned>(m_Types.AllocSize(k_Lane));
    if (stored)
    {
        m_Fn.RawStore(*stored, k_At, k_Align, false);
        return *stored;
    }
    return m_Fn.RawLoad(Ir(t), k_At, k_Align, false);
}

auto Backend::SimdMethod(const Expr& e) -> Value
{
    const std::string_view k_Op = std::string_view(e.m_Text).substr(std::string_view("simd.").size());
    const Type& t = e.m_CastType;
    const Type& lane = *t.m_Element;
    const bool k_IsSigned = lane.SignedInt();
    if (k_Op == "splat")
    {
        return m_Fn.Splat(Expression(*e.m_Args[0]), t.m_Length);
    }
    if (k_Op == "from_array")
    {
        // Lane i = element i (history.md#simd Lane semantics); O2 merges the loads.
        const auto k_From = View(*e.m_Args[0]);
        auto vector = m_Fn.Poison(Ir(t));
        for (uint64_t i = 0; i < t.m_Length; ++i)
        {
            const auto k_Index = m_Fn.Integer(m_Types.I64(), std::to_string(i));
            vector = m_Fn.InsertElement(vector, m_Fn.Load(m_Fn.Element(k_From, k_Index, true)), k_Index);
        }
        Consume(*e.m_Args[0]);
        return vector;
    }
    if (k_Op == "load")
    {
        return SimdMemory(e, nullptr);
    }
    if (k_Op == "shuffle")
    {
        const auto k_A = Expression(*e.m_Args[0]);
        const auto k_B = e.m_Args.size() == 3 ? Expression(*e.m_Args[1]) : k_A;
        std::vector<uint32_t> mask;
        for (const auto& index : e.m_Args.back()->m_Args)
        {
            mask.push_back(static_cast<uint32_t>(*index->m_Constant));
        }
        return m_Fn.Shuffle(k_A, k_B, mask);
    }
    const auto k_V = Expression(*e.m_Args[0]);
    if (lane.Floating() && e.m_Args.size() <= 2 && SimdLaneMathOp(k_Op))
    {
        return SimdLaneMath(e, k_Op, k_V);
    }
    if (k_Op == "store")
    {
        SimdMemory(e, &k_V);
        return Value{}; // `store` is void
    }
    if (k_Op == "select")
    {
        // D897: the mask lane's sign bit picks a.
        const auto k_Truth = m_Fn.Icmp(Pred::Slt, k_V, LaneInteger(k_V.m_Type, "0"));
        const auto k_A = Expression(*e.m_Args[1]);
        const auto k_B = Expression(*e.m_Args[2]);
        return m_Fn.Select(k_Truth, k_A, k_B);
    }
    if (k_Op == "any" || k_Op == "all")
    {
        const auto k_Truth = m_Fn.Icmp(Pred::Slt, k_V, LaneInteger(k_V.m_Type, "0"));
        return m_Fn.IntrinsicCall(std::string("llvm.vector.reduce.") + (k_Op == "any" ? "or." : "and.") +
                                      IntrinsicSuffix(k_Truth.m_Type),
                                  m_Types.I1(), {k_Truth});
    }
    if (k_Op == "to_bitmask")
    {
        const auto k_Truth = m_Fn.Icmp(Pred::Slt, k_V, LaneInteger(k_V.m_Type, "0"));
        const auto k_Packed = m_Fn.Cast(CastOp::Bitcast, k_Truth, m_Types.Integer(static_cast<unsigned>(t.m_Length)));
        return t.m_Length < 64 ? m_Fn.Cast(CastOp::Zext, k_Packed, m_Types.I64()) : k_Packed;
    }
    if (k_Op.starts_with("lanes_"))
    {
        const auto k_O = Expression(*e.m_Args[1]);
        const auto k_Cmp = k_Op.substr(std::string_view("lanes_").size());
        Value truth;
        if (lane.Floating())
        {
            const auto k_Pred = k_Cmp == "eq"   ? FPred::Oeq
                                : k_Cmp == "ne" ? FPred::Une
                                : k_Cmp == "lt" ? FPred::Olt
                                : k_Cmp == "le" ? FPred::Ole
                                : k_Cmp == "gt" ? FPred::Ogt
                                                : FPred::Oge;
            truth = m_Fn.Fcmp(k_Pred, LanesWide(k_V, t), LanesWide(k_O, t));
        }
        else
        {
            const auto k_Pred = k_Cmp == "eq"   ? Pred::Eq
                                : k_Cmp == "ne" ? Pred::Ne
                                : k_Cmp == "lt" ? (k_IsSigned ? Pred::Slt : Pred::Ult)
                                : k_Cmp == "le" ? (k_IsSigned ? Pred::Sle : Pred::Ule)
                                : k_Cmp == "gt" ? (k_IsSigned ? Pred::Sgt : Pred::Ugt)
                                                : (k_IsSigned ? Pred::Sge : Pred::Uge);
            truth = m_Fn.Icmp(k_Pred, k_V, k_O);
        }
        return m_Fn.Cast(CastOp::Sext, truth, Ir(e.m_Type)); // D898: all ones / zero
    }
    if (k_Op == "min_fast" || k_Op == "max_fast")
    {
        const auto k_O = Expression(*e.m_Args[1]);
        const auto k_A = LanesWide(k_V, t);
        const auto k_B = LanesWide(k_O, t);
        const auto k_Cond = m_Fn.Fcmp(k_Op == "min_fast" ? FPred::Olt : FPred::Ogt, k_A, k_B);
        return LanesNarrow(m_Fn.Select(k_Cond, k_A, k_B), t);
    }
    if (k_Op == "min" || k_Op == "max")
    {
        const auto k_O = Expression(*e.m_Args[1]);
        if (lane.Floating())
        {
            return LanesNarrow(
                LaneIntrinsic(k_Op == "min" ? "minimumnum" : "maximumnum", {LanesWide(k_V, t), LanesWide(k_O, t)}), t);
        }
        const std::string k_Name = std::string(k_IsSigned ? "s" : "u") + std::string(k_Op);
        return LaneIntrinsic(k_Name, {k_V, k_O});
    }
    if (k_Op == "abs")
    {
        if (lane.Floating())
        {
            return m_Fn.IntrinsicCall("llvm.fabs." + IntrinsicSuffix(k_V.m_Type), k_V.m_Type, {k_V});
        }
        // Scalar rule per lane: |MIN| does not fit (P0001).
        Guard(AnyLane(m_Fn.Icmp(Pred::Eq, k_V, LaneInteger(k_V.m_Type, WideDecimal(Minimum(lane))))), "P0001",
              e.m_Span);
        return m_Fn.IntrinsicCall("llvm.abs." + IntrinsicSuffix(k_V.m_Type), k_V.m_Type, {k_V, m_Fn.Boolean(false)});
    }
    if (k_Op == "sqrt")
    {
        return LanesNarrow(LaneIntrinsic("sqrt", {LanesWide(k_V, t)}), t);
    }
    if (k_Op == "floor" || k_Op == "ceil" || k_Op == "round" || k_Op == "trunc")
    {
        // `round` = half away from zero; f16 / bf16 lanes are exact through f32; no libm call
        // below SSE4.1 (D931).
        return LanesNarrow(FloatRounding(k_Op, LanesWide(k_V, t)), t);
    }
    if (k_Op == "mul_add")
    {
        const auto k_B = Expression(*e.m_Args[1]);
        const auto k_C = Expression(*e.m_Args[2]);
        if (lane.Half())
        {
            const auto k_F64s = m_Types.Vector(t.m_Length, m_Types.F64());
            const auto k_A = m_Fn.Cast(CastOp::FPExt, k_V, k_F64s);
            const auto k_BF64 = m_Fn.Cast(CastOp::FPExt, k_B, k_F64s);
            const auto k_CF64 = m_Fn.Cast(CastOp::FPExt, k_C, k_F64s);
            if (lane.m_Name == "bf16")
            {
                // Exact product (16 <= 53 bits, exponent range well inside f64) + error-free
                // TwoSum(p, c), then round-to-odd into f64 so the single FPTrunc to bf16 cannot
                // double-round even when |c| <= 0.5 * ulp_f64(a * b).
                const auto k_P = m_Fn.Binary(BinOp::FMul, k_A, k_BF64);
                const auto k_S = m_Fn.Binary(BinOp::FAdd, k_P, k_CF64);
                const auto k_Vsum = m_Fn.Binary(BinOp::FSub, k_S, k_P);
                const auto k_E =
                    m_Fn.Binary(BinOp::FAdd, m_Fn.Binary(BinOp::FSub, k_P, m_Fn.Binary(BinOp::FSub, k_S, k_Vsum)),
                                m_Fn.Binary(BinOp::FSub, k_CF64, k_Vsum));
                const auto k_I64s = m_Types.Vector(t.m_Length, m_Types.I64());
                const auto k_SBits = m_Fn.Cast(CastOp::Bitcast, k_S, k_I64s);
                const auto k_EBits = m_Fn.Cast(CastOp::Bitcast, k_E, k_I64s);
                const auto k_ZeroI64 = LaneInteger(k_I64s, "0");
                const auto k_OneI64 = LaneInteger(k_I64s, "1");
                const auto k_NegOneI64 = LaneInteger(k_I64s, "-1");
                const auto k_ZeroF64 = m_Fn.Splat(m_Fn.FloatingConstant(m_Types.F64(), FloatingBits(0.0)), t.m_Length);
                const auto k_Even = m_Fn.Icmp(Pred::Eq, m_Fn.Binary(BinOp::And, k_SBits, k_OneI64), k_ZeroI64);
                const auto k_NonZeroE = m_Fn.Binary(BinOp::Or, m_Fn.Fcmp(FPred::Olt, k_E, k_ZeroF64),
                                                    m_Fn.Fcmp(FPred::Ogt, k_E, k_ZeroF64));
                const auto k_SameSign = m_Fn.Icmp(Pred::Sge, m_Fn.Binary(BinOp::Xor, k_SBits, k_EBits), k_ZeroI64);
                const auto k_Delta = m_Fn.Select(k_SameSign, k_OneI64, k_NegOneI64);
                const auto k_Adjusted = m_Fn.Select(m_Fn.Binary(BinOp::And, k_Even, k_NonZeroE),
                                                    m_Fn.Binary(BinOp::Add, k_SBits, k_Delta), k_SBits);
                return m_Fn.Cast(CastOp::FPTrunc, m_Fn.Cast(CastOp::Bitcast, k_Adjusted, k_F64s), Ir(t));
            }
            // D-H7.5: f16 is exact in f64 (max non-overflow exponent 15 -> 15 - 53 = -38 < -24 min subnormal).
            const auto k_R = FloatFma(k_A, k_BF64, k_CF64);
            return m_Fn.Cast(CastOp::FPTrunc, k_R, Ir(t));
        }
        return FloatFma(k_V, k_B, k_C);
    }
    if (k_Op == "reduce_add")
    {
        if (lane.Floating())
        {
            if (lane.Half())
            {
                return LaneFold(e, k_V, "add");
            }
            // Ordered: start -0.0, no reassoc -> sequential (history.md#simd Lane semantics).
            const auto k_Start = m_Fn.FloatingConstant(Ir(lane), FloatingBits(-0.0));
            return m_Fn.IntrinsicCall("llvm.vector.reduce.fadd." + IntrinsicSuffix(k_V.m_Type), Ir(lane),
                                      {k_Start, k_V});
        }
        return CheckedReduceAdd(e, k_V);
    }
    if (k_Op == "reduce_min" || k_Op == "reduce_max")
    {
        if (lane.Floating())
        {
            return LaneFold(e, k_V, k_Op == "reduce_min" ? "min" : "max");
        }
        const std::string k_Name = std::string("llvm.vector.reduce.") + (k_IsSigned ? "s" : "u") +
                                   (k_Op == "reduce_min" ? "min." : "max.") + IntrinsicSuffix(k_V.m_Type);
        return m_Fn.IntrinsicCall(k_Name, Ir(lane), {k_V});
    }
    if (k_Op == "reduce_and" || k_Op == "reduce_or" || k_Op == "reduce_xor")
    {
        return m_Fn.IntrinsicCall("llvm.vector." + std::string(k_Op.substr(0, 6)) + "." + std::string(k_Op.substr(7)) +
                                      "." + IntrinsicSuffix(k_V.m_Type),
                                  Ir(lane), {k_V});
    }
    FailInternal("internal error: unknown Simd method " + e.m_Text);
    return {};
}
} // namespace Agni::Lowering
