#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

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

namespace Agni::Lowering
{
auto Backend::Cast(const Value& v, const Type& from, const Type& to, Span span, std::optional<Wide> bound) -> Value
{
    if (from == to)
    {
        return v;
    }
    if (from.Simd())
    {
        // H7.3 (spec SIMD rule 4): lane by lane with the scalar `as` rules, so each lane keeps
        // its check (P0004); O2 merges the lanes back into vector code.
        auto out = m_Fn.Poison(Ir(to));
        for (uint64_t i = 0; i < from.m_Length; ++i)
        {
            const auto k_Index = m_Fn.Integer(m_Types.I64(), std::to_string(i));
            const auto k_Lane = Cast(m_Fn.ExtractElement(v, k_Index), *from.m_Element, *to.m_Element, span);
            out = m_Fn.InsertElement(out, k_Lane, k_Index);
        }
        return out;
    }
    if (from.Character())
    {
        // A char is its u32 scalar: `as u32` is no instruction, other widths cast from u32.
        return Cast(v, Type{"u32"}, to, span);
    }
    const auto k_Target = Ir(to);
    auto bits = [&](class IrType type, double x)
    {
        return m_Fn.FloatingConstant(type, FloatingBits(x));
    };
    // A finite value that overflows a narrower float traps (P0004), +-inf and NaN pass.
    const auto k_GuardFiniteRange = [&](double bound, bool inclusive)
    {
        const auto k_Lower = m_Fn.Fcmp(inclusive ? FPred::Ole : FPred::Olt, v, bits(v.m_Type, -bound));
        const auto k_Upper = m_Fn.Fcmp(inclusive ? FPred::Oge : FPred::Ogt, v, bits(v.m_Type, bound));
        const auto k_Beyond = m_Fn.Binary(BinOp::Or, k_Lower, k_Upper);
        const auto k_PosInf = m_Fn.Fcmp(FPred::Oeq, v, bits(v.m_Type, std::numeric_limits<double>::infinity()));
        const auto k_NegInf = m_Fn.Fcmp(FPred::Oeq, v, bits(v.m_Type, -std::numeric_limits<double>::infinity()));
        const auto k_Infinite = m_Fn.Binary(BinOp::Or, k_PosInf, k_NegInf);
        const auto k_Finite = m_Fn.Binary(BinOp::Xor, k_Infinite, m_Fn.Boolean(true));
        Guard(m_Fn.Binary(BinOp::And, k_Beyond, k_Finite), "P0004", span);
    };
    if (from.Half())
    {
        // H7.2: f16 / bf16 widen exactly; every other target converts from that f32.
        if (to.m_Name == "f64")
        {
            return m_Fn.Cast(CastOp::FPExt, v, k_Target);
        }
        const auto k_Wide = m_Fn.Cast(CastOp::FPExt, v, m_Types.F32());
        return to.m_Name == "f32" ? k_Wide : Cast(k_Wide, Type{"f32"}, to, span);
    }
    if (to.Half())
    {
        // H7.2 (D900): one rounding. Integers <= 53 bits (and all non-overflowing f16 inputs)
        // go through f64 exactly; wide integers -> bf16 round-to-odd at 53 bits first so the
        // single fptrunc matches IntegerToFloating (no double rounding).
        if (from.Integer())
        {
            using UWide = Agni::UnsignedWide;
            const Wide k_Overflow =
                to.m_Name == "f16" ? Wide{65520} : static_cast<Wide>((UWide{1} << 128U) - (UWide{1} << 119U));
            if (Maximum(from) >= k_Overflow)
            {
                auto high = m_Fn.Icmp(from.SignedInt() ? Pred::Sge : Pred::Uge, v,
                                      m_Fn.Integer(v.m_Type, WideDecimal(k_Overflow)));
                if (from.SignedInt() && Minimum(from) <= -k_Overflow)
                {
                    const auto k_Low = m_Fn.Icmp(Pred::Sle, v, m_Fn.Integer(v.m_Type, WideDecimal(-k_Overflow)));
                    high = m_Fn.Binary(BinOp::Or, high, k_Low);
                }
                Guard(high, "P0004", span);
            }
            if (to.m_Name == "bf16" && from.Bits() > 53)
            {
                const bool k_Signed = from.SignedInt();
                const class IrType k_IntType = v.m_Type;
                const auto k_Zero = m_Fn.Integer(k_IntType, "0");
                const auto k_One = m_Fn.Integer(k_IntType, "1");
                const auto k_Neg = k_Signed ? m_Fn.Icmp(Pred::Slt, v, k_Zero) : Value{};
                const auto k_Mag = k_Signed ? m_Fn.Select(k_Neg, m_Fn.Binary(BinOp::Sub, k_Zero, v), v) : v;
                const auto k_Lz =
                    m_Fn.IntrinsicCall("llvm.ctlz." + k_IntType.Text(), k_IntType, {k_Mag, m_Fn.Boolean(false)});
                const auto k_Threshold = m_Fn.Integer(k_IntType, std::to_string(from.Bits() - 53));
                const auto k_Need = m_Fn.Icmp(Pred::Ult, k_Lz, k_Threshold);
                const auto k_Shift = m_Fn.Select(k_Need, m_Fn.Binary(BinOp::Sub, k_Threshold, k_Lz), k_Zero);
                const auto k_Bit = m_Fn.Binary(BinOp::Shl, k_One, k_Shift);
                const auto k_LowMask = m_Fn.Binary(BinOp::Sub, k_Bit, k_One);
                const auto k_HasLow = m_Fn.Icmp(Pred::Ne, m_Fn.Binary(BinOp::And, k_Mag, k_LowMask), k_Zero);
                const auto k_Sticky = m_Fn.Select(k_HasLow, k_Bit, k_Zero);
                const auto k_KeepMask = m_Fn.Binary(BinOp::Xor, k_LowMask, m_Fn.Integer(k_IntType, "-1"));
                const auto k_ExactMag = m_Fn.Binary(BinOp::Or, m_Fn.Binary(BinOp::And, k_Mag, k_KeepMask), k_Sticky);
                const auto k_WideMag = m_Fn.Cast(CastOp::UIToFP, k_ExactMag, m_Types.F64());
                const auto k_Wide = k_Signed ? m_Fn.Select(k_Neg, m_Fn.Fneg(k_WideMag), k_WideMag) : k_WideMag;
                return m_Fn.Cast(CastOp::FPTrunc, k_Wide, k_Target);
            }
            const auto k_Wide = m_Fn.Cast(from.SignedInt() ? CastOp::SIToFP : CastOp::UIToFP, v, m_Types.F64());
            return m_Fn.Cast(CastOp::FPTrunc, k_Wide, k_Target);
        }
        // IEEE-754 round-to-nearest-even overflow midpoints (exact in both f32 and f64):
        // f16: 0x1.ffep15 (65520.0); bf16: 0x1.ffp127 (2^128 - 2^119).
        const double k_Overflow = to.m_Name == "f16" ? 65520.0 : 0x1.ffp127;
        k_GuardFiniteRange(k_Overflow, true);
        return m_Fn.Cast(CastOp::FPTrunc, v, k_Target);
    }
    if (from.Integer() && to.Floating())
    {
        // D51: values that round to +inf as f32 (only u128 reaches 2^128 - 2^103) trap.
        if (to.m_Name == "f32" && Maximum(from) >= F32OverflowInteger())
        {
            const auto k_Inf = m_Fn.Icmp(from.SignedInt() ? Pred::Sge : Pred::Uge, v,
                                         m_Fn.Integer(v.m_Type, WideDecimal(F32OverflowInteger())));
            Guard(k_Inf, "P0004", span);
        }
        return m_Fn.Cast(from.SignedInt() ? CastOp::SIToFP : CastOp::UIToFP, v, k_Target);
    }
    if (from.Floating() && to.Integer())
    {
        // Truncate, then check (floating_in_integer_range): valid iff min - 1 < v < 2^value_bits.
        // When min - 1 is not exact in the source type, no value lies between it and min, so
        // `v < min` is the same test.
        const Wide k_Below = Minimum(to) - 1;
        const double k_BelowValue =
            from.m_Name == "f32" ? static_cast<double>(static_cast<float>(k_Below)) : static_cast<double>(k_Below);
        const bool k_Exact = static_cast<Wide>(k_BelowValue) == k_Below;
        const auto k_Low = k_Exact ? m_Fn.Fcmp(FPred::Ole, v, bits(v.m_Type, k_BelowValue))
                                   : m_Fn.Fcmp(FPred::Olt, v, bits(v.m_Type, static_cast<double>(Minimum(to))));
        const int k_ValueBits = to.Bits() - (to.SignedInt() ? 1 : 0);
        // D51: 2^128 is no f32; every finite f32 lies below it, so the bound is +inf.
        const double k_Top = std::ldexp(1.0, k_ValueBits);
        const bool k_BeyondF32 = from.m_Name == "f32" && k_Top > static_cast<double>(std::numeric_limits<float>::max());
        const auto k_High =
            m_Fn.Fcmp(FPred::Oge, v, bits(v.m_Type, k_BeyondF32 ? std::numeric_limits<double>::infinity() : k_Top));
        const auto k_Nan = m_Fn.Fcmp(FPred::Uno, v, v);
        const auto k_Range = m_Fn.Binary(BinOp::Or, k_Low, k_High);
        const auto k_Invalid = m_Fn.Binary(BinOp::Or, k_Nan, k_Range);
        Guard(k_Invalid, "P0004", span);
        return m_Fn.Cast(to.SignedInt() ? CastOp::FPToSI : CastOp::FPToUI, v, k_Target);
    }
    if (from.Floating() && to.Floating())
    {
        if (to.m_Name == "f32")
        {
            // IEEE-754 round-to-nearest-even: finite values strictly inside
            // (-0x1.ffffffp127, 0x1.ffffffp127) round to <= FLT_MAX; at or past
            // +-0x1.ffffffp127 (0x47EF_FFFF_F000_0000) they overflow to +-inf.
            k_GuardFiniteRange(0x1.ffffffp127, true);
        }
        return m_Fn.Cast(from.Bits() > to.Bits() ? CastOp::FPTrunc : CastOp::FPExt, v, k_Target);
    }
    // Check in the source type before truncation or sign change. A bound is only checked when it
    // lies inside the source range, so it is representable there (no i128: FastISel misses it).
    const bool k_Contained = bound && *bound <= Maximum(to); // [0, bound] fits `to`
    const bool k_CheckLow = !k_Contained && Minimum(to) > Minimum(from);
    const bool k_CheckHigh = !k_Contained && Maximum(to) < Maximum(from);
    if (k_CheckLow || k_CheckHigh)
    {
        const auto& sourceType = v.m_Type;
        const bool k_Sign = from.SignedInt();
        std::optional<Value> invalid;
        if (k_CheckLow)
        {
            invalid = m_Fn.Icmp(Pred::Slt, v, m_Fn.Integer(sourceType, WideDecimal(Minimum(to))));
        }
        if (k_CheckHigh)
        {
            const auto k_High =
                m_Fn.Icmp(k_Sign ? Pred::Sgt : Pred::Ugt, v, m_Fn.Integer(sourceType, WideDecimal(Maximum(to))));
            invalid = invalid ? m_Fn.Binary(BinOp::Or, *invalid, k_High) : k_High;
        }
        Guard(*invalid, "P0004", span);
    }
    if (from.Bits() == to.Bits())
    {
        // Same width: signedness is not part of the IR type.
        return v;
    }
    return m_Fn.Cast(from.Bits() > to.Bits() ? CastOp::Trunc
                     : from.SignedInt()      ? CastOp::Sext
                                             : CastOp::Zext,
                     v, k_Target);
}
auto Backend::Arithmetic(const Expr& e, const Value& x, const Value& y) -> Value
{
    const auto& t = e.m_Args[0]->m_Type;
    if (t.Simd())
    {
        return SimdArithmetic(e, x, y);
    }
    const auto& op = e.m_Text;
    if (t.Floating())
    {
        // H7.2: each f16 / bf16 operation runs in f32 and rounds back once (exact for
        // + - * /: 24 >= 2 * 11 + 2); compares are exact in f32.
        const bool k_Half = t.Half();
        const auto k_Left = k_Half ? m_Fn.Cast(CastOp::FPExt, x, m_Types.F32()) : x;
        const auto k_Right = k_Half ? m_Fn.Cast(CastOp::FPExt, y, m_Types.F32()) : y;
        if (op == "+" || op == "-" || op == "*" || op == "/")
        {
            const auto k_Out = m_Fn.Binary(op == "+"   ? BinOp::FAdd
                                           : op == "-" ? BinOp::FSub
                                           : op == "*" ? BinOp::FMul
                                                       : BinOp::FDiv,
                                           k_Left, k_Right);
            return k_Half ? m_Fn.Cast(CastOp::FPTrunc, k_Out, x.m_Type) : k_Out;
        }
        const auto k_Predicate = op == "=="   ? FPred::Oeq
                                 : op == "!=" ? FPred::Une
                                 : op == "<"  ? FPred::Olt
                                 : op == "<=" ? FPred::Ole
                                 : op == ">"  ? FPred::Ogt
                                              : FPred::Oge;
        return m_Fn.Fcmp(k_Predicate, k_Left, k_Right);
    }
    const bool k_IsSigned = t.SignedInt();
    if (op == "+%" || op == "-%" || op == "*%")
    {
        // D49: two's-complement wrap = the plain instruction, no overflow check.
        return m_Fn.Binary(op == "+%" ? BinOp::Add : op == "-%" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (m_ElideCurrentIncrementOverflow && op == "+" && t.Integer())
    {
        return m_Fn.Binary(BinOp::Add, x, y);
    }
    if ((op == "+" || op == "-" || op == "*") && t.Integer() && m_ProvenNoOverflowExprs.contains(&e))
    {
        return m_Fn.Binary(op == "+" ? BinOp::Add : op == "-" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (!k_IsSigned && op == "+")
    {
        // Expose plain `add` + `icmp ult` so early GVN/SCEV see loop-index arithmetic
        // before overflow checks fold (LLVM SelectionDAG still lowers to `add` + `jc`).
        auto value = m_Fn.Binary(BinOp::Add, x, y);
        Guard(m_Fn.Icmp(Pred::Ult, value, x), "P0001", e.m_Span);
        return value;
    }
    if (!k_IsSigned && op == "-")
    {
        // Unsigned `x - y` borrows iff `x < y`; exposing plain `sub` after the guard
        // lets GVN/LoopLoadElimination forward `dst[i - 1]` in a register.
        Guard(m_Fn.Icmp(Pred::Ult, x, y), "P0001", e.m_Span);
        return m_Fn.Binary(BinOp::Sub, x, y);
    }
    if (op == "+" || op == "-" || op == "*")
    {
        const auto k_Kind = op == "+"   ? (k_IsSigned ? Overflow::SAdd : Overflow::UAdd)
                            : op == "-" ? (k_IsSigned ? Overflow::SSub : Overflow::USub)
                                        : (k_IsSigned ? Overflow::SMul : Overflow::UMul);
        const auto k_Pair = m_Fn.Overflow(k_Kind, x, y);
        auto value = m_Fn.Extract(k_Pair, 0);
        const auto k_Overflow = m_Fn.Extract(k_Pair, 1);
        Guard(k_Overflow, "P0001", e.m_Span);
        return value;
    }
    if (op == "/" || op == "%")
    {
        const auto k_Zero = m_Fn.Icmp(Pred::Eq, y, m_Fn.Integer(x.m_Type, "0"));
        Guard(k_Zero, "P0002", e.m_Span);
        if (k_IsSigned)
        {
            const auto k_Low = m_Fn.Icmp(Pred::Eq, x, m_Fn.Integer(x.m_Type, WideDecimal(Minimum(t))));
            const auto k_Neg = m_Fn.Icmp(Pred::Eq, y, m_Fn.Integer(x.m_Type, "-1"));
            const auto k_Invalid = m_Fn.Binary(BinOp::And, k_Low, k_Neg);
            Guard(k_Invalid, "P0001", e.m_Span);
        }
        const auto k_Kind =
            op == "/" ? (k_IsSigned ? BinOp::SDiv : BinOp::UDiv) : (k_IsSigned ? BinOp::SRem : BinOp::URem);
        return m_Fn.Binary(k_Kind, x, y);
    }
    if (op == "<<" || op == ">>")
    {
        // D48: guard in the count's own width (no i128 widening). When the operand width fits
        // the count type, one unsigned `count >= bits` also rejects negative signed counts;
        // otherwise every non-negative count is in range and only `count < 0` traps. That
        // second case is signed only: the smallest unsigned count (u8, max 255) holds 128.
        // Invariant: operand width <= 128 and every unsigned count type holds >= 128, so the
        // `else` below is reached for signed counts only (`Slt count, 0` is the right test).
        const auto& count = e.m_Args[1]->m_Type;
        const Wide k_Width = t.Bits();
        // RF2.d.5 (F-040): a constant count in [0, bits) cannot trap: no guard, so
        // `raw >> 60` on a u64 reaches no agni_panic (--deny-panic-from stays quiet).
        const auto& folded = e.m_Args[1]->m_Constant;
        const bool k_InRange = folded && *folded >= 0 && *folded < k_Width;
        Value invalid;
        if (k_InRange)
        {
            // nothing to check
        }
        else if (k_Width <= Maximum(count))
        {
            invalid = m_Fn.Icmp(Pred::Uge, y, m_Fn.Integer(y.m_Type, std::to_string(t.Bits())));
        }
        else
        {
            if (!count.SignedInt())
            {
                FailInternal("internal error: unsigned shift count narrower than operand");
                return {};
            }
            invalid = m_Fn.Icmp(Pred::Slt, y, m_Fn.Integer(y.m_Type, "0"));
        }
        if (!k_InRange)
        {
            Guard(invalid, "P0003", e.m_Span);
        }
        const auto k_Narrowed = count.Bits() == t.Bits()  ? y
                                : count.Bits() > t.Bits() ? m_Fn.Cast(CastOp::Trunc, y, x.m_Type)
                                                          : m_Fn.Cast(CastOp::Zext, y, x.m_Type);
        const auto k_Kind = op == "<<" ? BinOp::Shl : k_IsSigned ? BinOp::AShr : BinOp::LShr;
        return m_Fn.Binary(k_Kind, x, k_Narrowed);
    }
    if (op == "&" || op == "|" || op == "^")
    {
        return m_Fn.Binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y);
    }
    const auto k_Pred = op == "=="   ? Pred::Eq
                        : op == "!=" ? Pred::Ne
                        : op == "<"  ? (k_IsSigned ? Pred::Slt : Pred::Ult)
                        : op == "<=" ? (k_IsSigned ? Pred::Sle : Pred::Ule)
                        : op == ">"  ? (k_IsSigned ? Pred::Sgt : Pred::Ugt)
                                     : (k_IsSigned ? Pred::Sge : Pred::Uge);
    return m_Fn.Icmp(k_Pred, x, y);
}
auto Backend::ByteOperation(const Expr& e) -> std::optional<Value>
{
    const auto& op = e.m_Text;
    if (op == "bytes_of" || op == "bytes_of_mut")
    {
        // The view covers the referent's bytes: {&v, size_of(T)}.
        const auto k_Data = Expression(*e.m_Args[0]);
        const auto k_View = m_Fn.Insert(m_Fn.Poison(Ir(e.m_Type)), k_Data, 0);
        return m_Fn.Insert(k_View, m_Fn.SizeOf(Ir(e.m_CastType)), 1);
    }
    if (op == "uninit_value")
    {
        return m_Fn.Poison(Ir(e.m_CastType)); // H2.3c: an SSA Uninit<T> starts as poison
    }
    if (op != "read_from" && op != "zeroed" && op != "c_zeroed" && op != "bitcast" && op != "transmute")
    {
        return std::nullopt; // not a byte op: no cast_type to lower
    }
    const auto k_Target = Ir(e.m_CastType);
    if (op == "read_from")
    {
        // Bounds-checked unaligned copy (P0006): offset > len || len - offset < size_of(T),
        // compared before subtracting.
        const auto k_Bytes = Expression(*e.m_Args[0]);
        const auto k_At = Expression(*e.m_Args[1]);
        const auto k_Length = m_Fn.Extract(k_Bytes, 1);
        const auto k_Beyond = m_Fn.Icmp(Pred::Ugt, k_At, k_Length);
        const auto k_Rest = m_Fn.Binary(BinOp::Sub, k_Length, k_At);
        const auto k_ShortTail = m_Fn.Icmp(Pred::Ult, k_Rest, m_Fn.SizeOf(k_Target));
        Guard(m_Fn.Binary(BinOp::Or, k_Beyond, k_ShortTail), "P0006", e.m_Span);
        const auto k_Start = m_Fn.PointerOffset(m_Fn.Extract(k_Bytes, 0), m_Types.I8(), k_At, true);
        return m_Fn.RawLoad(k_Target, k_Start, 1, false);
    }
    if (op == "zeroed" || op == "c_zeroed")
    {
        const auto k_Slot = Scratch(e.m_CastType);
        m_Fn.RawMemory("llvm.memset.p0.i64", k_Slot.Value(m_Types), m_Fn.Integer(m_Types.I8(), "0"),
                       m_Fn.SizeOf(k_Target));
        return m_Fn.RawLoad(k_Target, k_Slot.Value(m_Types), 0, false);
    }
    if (op == "bitcast" || op == "transmute")
    {
        // Through memory: the source's bytes reread as the (equal-sized) target type; align 1
        // because the target may need more alignment than the source slot has.
        const auto& value = *e.m_Args[0];
        const auto k_Slot = Scratch(value.m_Type);
        if (Memory(value.m_Type))
        {
            Into(value, k_Slot);
        }
        else
        {
            m_Fn.Store(Expression(value), k_Slot);
        }
        Consume(value);
        auto result = m_Fn.RawLoad(k_Target, k_Slot.Value(m_Types), 1, false);
        if (op == "transmute" && e.m_CastType->Pointer())
        {
            Nonzero(result, e.m_Span); // H2.4a (D587): a direct `T*` target only
        }
        return result;
    }
    return std::nullopt;
}
// D931: whether the target computes `feature`'s instructions itself. Only x86-64 lacks any of
// them at its baseline (aarch64 has frintm / frintp / frintz / frinta and fmadd).
auto Backend::TargetNative(std::string_view feature) -> bool
{
    const auto* target = m_Program.m_Build.m_Target;
    if (target && std::string_view(target->m_Arch) != "x86_64")
    {
        return true;
    }
    auto found = m_NativeFeatures.find(feature);
    if (found == m_NativeFeatures.end())
    {
        found =
            m_NativeFeatures.emplace(std::string(feature), target && m_Program.m_Build.TargetFeature(feature)).first;
    }
    return found->second;
}
// D931: `llvm.floor` / `ceil` / `trunc` / `round` without SSE4.1 become libm calls, which Linux
// programs do not link. Inline instead: |x| < 2^(p-1) converts to an integer exactly
// (cvttsd2si), sign restored (-0.4 -> -0.0); floor / ceil step one from that, round adds +-1
// when the exact fraction |x| - |t| >= 0.5 (half away from zero); larger, inf and NaN stay.
auto Backend::FloatRounding(std::string_view op, const Value& x) -> Value
{
    const class IrType k_Type = x.m_Type;
    const bool k_Vector = k_Type->m_Kind == IrTypeNode::Kind::Vector;
    const class IrType k_Scalar = k_Vector ? k_Type->m_Element : k_Type;
    const bool k_F32 = k_Scalar->m_Kind == IrTypeNode::Kind::Float;
    const auto k_Call = [&](std::string_view name, const std::vector<Value>& args)
    {
        return m_Fn.IntrinsicCall("llvm." + std::string(name) + "." + IntrinsicSuffix(k_Type), k_Type, args);
    };
    if (TargetNative("sse4.1"))
    {
        return k_Call(op, {x});
    }
    const auto k_Constant = [&](double value)
    {
        const auto k_C = m_Fn.FloatingConstant(k_Scalar, FloatingBits(value));
        return k_Vector ? m_Fn.Splat(k_C, k_Type->m_Length) : k_C;
    };
    const class IrType k_Whole = k_F32 ? m_Types.I32() : m_Types.I64();
    const auto k_A = k_Call("fabs", {x});
    const auto k_T =
        k_Call("copysign",
               {m_Fn.Cast(CastOp::SIToFP,
                          m_Fn.Cast(CastOp::FPToSI, x, k_Vector ? m_Types.Vector(k_Type->m_Length, k_Whole) : k_Whole),
                          k_Type),
                x});
    Value r = k_T;
    if (op == "floor")
    {
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Ogt, k_T, x), m_Fn.Binary(BinOp::FSub, k_T, k_Constant(1.0)), k_T);
    }
    else if (op == "ceil")
    {
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Olt, k_T, x), m_Fn.Binary(BinOp::FAdd, k_T, k_Constant(1.0)), k_T);
    }
    else if (op == "round")
    {
        const auto k_Fraction = m_Fn.Binary(BinOp::FSub, k_A, k_Call("fabs", {k_T}));
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Oge, k_Fraction, k_Constant(0.5)),
                        m_Fn.Binary(BinOp::FAdd, k_T, k_Call("copysign", {k_Constant(1.0), x})), k_T);
    }
    return m_Fn.Select(m_Fn.Fcmp(FPred::Olt, k_A, k_Constant(k_F32 ? 0x1p23 : 0x1p52)), r, x);
}
// D931: `llvm.fma` without the FMA feature becomes a libm `fma` call: call the exact software
// fma member of builtins.a instead (agni_math_fma{f}, runtime/math.cpp), lane by lane.
auto Backend::FloatFma(const Value& a, const Value& b, const Value& c) -> Value
{
    const class IrType k_Type = a.m_Type;
    if (TargetNative("fma"))
    {
        return m_Fn.IntrinsicCall("llvm.fma." + IntrinsicSuffix(k_Type), k_Type, {a, b, c});
    }
    const bool k_Vector = k_Type->m_Kind == IrTypeNode::Kind::Vector;
    const class IrType k_Scalar = k_Vector ? k_Type->m_Element : k_Type;
    const auto& callee =
        m_Module.LookupCallee(k_Scalar->m_Kind == IrTypeNode::Kind::Float ? "agni_math_fmaf" : "agni_math_fma");
    if (!k_Vector)
    {
        return m_Fn.Call(callee, {a, b, c}).value_or(Value{});
    }
    Value r = m_Fn.Poison(k_Type);
    for (uint64_t i = 0; i < k_Type->m_Length; ++i)
    {
        const auto k_At = m_Fn.Integer(m_Types.I64(), std::to_string(i));
        const auto k_Lane = m_Fn.Call(
            callee, {m_Fn.ExtractElement(a, k_At), m_Fn.ExtractElement(b, k_At), m_Fn.ExtractElement(c, k_At)});
        if (!k_Lane || HasFailure())
        {
            return {};
        }
        r = m_Fn.InsertElement(r, *k_Lane, k_At);
    }
    return r;
}
auto Backend::FloatMethod(const Expr& e) -> Value
{
    // H7.7 (D-H7.10, D920-D923): `float.<op>` on an f32 / f64 receiver.
    const std::string_view k_Op = std::string_view(e.m_Text).substr(std::string_view("float.").size());
    const Type& t = e.m_CastType;
    const class IrType k_It = Ir(t);
    const bool k_F32 = t.m_Name == "f32";
    const std::string k_Suffix = k_F32 ? "f32" : "f64";
    const auto k_X = Expression(*e.m_Args[0]);
    const auto k_Operand = [&](size_t i)
    {
        return Expression(*e.m_Args[i]);
    };
    const auto k_Constant = [&](double value)
    {
        return m_Fn.FloatingConstant(k_It,
                                     FloatingBits(k_F32 ? static_cast<double>(static_cast<float>(value)) : value));
    };
    const auto k_Intrinsic = [&](const std::string& name, const std::vector<Value>& args)
    {
        return m_Fn.IntrinsicCall("llvm." + name + "." + k_Suffix, k_It, args);
    };
    // The vendored LLVM libc symbol (runtime/math.cpp): libm name, `f` suffix for f32.
    const auto k_Runtime = [&](std::string_view name, const std::vector<Value>& args)
    {
        const auto& callee = m_Module.LookupCallee("agni_math_" + std::string(name) + (k_F32 ? "f" : ""));
        const std::vector<Arg> k_Passed(args.begin(), args.end());
        return m_Fn.Call(callee, k_Passed).value_or(Value{});
    };
    if (k_Op == "floor" || k_Op == "ceil" || k_Op == "round" || k_Op == "trunc")
    {
        return FloatRounding(k_Op, k_X);
    }
    if (k_Op == "sqrt" || k_Op == "abs")
    {
        return k_Intrinsic(k_Op == "abs" ? "fabs" : "sqrt", {k_X});
    }
    if (k_Op == "copysign")
    {
        return k_Intrinsic("copysign", {k_X, k_Operand(1)});
    }
    if (k_Op == "round_ties_even")
    {
        // Inline, no `roundeven` libcall (UCRT lacks it; x86-64 v1 has no roundsd):
        // |x| < 2^p-1 -> (|x| + 2^p-1) - 2^p-1 rounds ties to even exactly; sign restored (-0.4 ->
        // -0.0); larger, inf and NaN are already integral.
        const auto k_A = k_Intrinsic("fabs", {k_X});
        const auto k_Big = k_Constant(k_F32 ? 0x1p23 : 0x1p52);
        const auto k_Rounded = m_Fn.Binary(BinOp::FSub, m_Fn.Binary(BinOp::FAdd, k_A, k_Big), k_Big);
        return m_Fn.Select(m_Fn.Fcmp(FPred::Olt, k_A, k_Big), k_Intrinsic("copysign", {k_Rounded, k_X}), k_X);
    }
    if (k_Op == "mul_add")
    {
        const auto k_B = k_Operand(1);
        return FloatFma(k_X, k_B, k_Operand(2));
    }
    if (k_Op == "fract")
    {
        return m_Fn.Binary(BinOp::FSub, k_X, FloatRounding("trunc", k_X)); // exact (Rust fract)
    }
    if (k_Op == "signum")
    {
        // NaN stays NaN, else +-1 by the sign bit (Rust signum: -0.0 -> -1.0).
        return m_Fn.Select(m_Fn.Fcmp(FPred::Uno, k_X, k_X), k_X, k_Intrinsic("copysign", {k_Constant(1.0), k_X}));
    }
    if (k_Op == "clamp")
    {
        // D922 overruled (H7.7f, Rust f64::clamp): `!(lo <= hi)` (lo > hi or a NaN bound)
        // panics P0011; then `x < lo ? lo : x > hi ? hi : x`, NaN x stays NaN.
        const auto k_Lo = k_Operand(1);
        const auto k_Hi = k_Operand(2);
        Guard(m_Fn.Binary(BinOp::Xor, m_Fn.Fcmp(FPred::Ole, k_Lo, k_Hi), m_Fn.Boolean(true)), "P0011.clamp", e.m_Span);
        const auto k_Upper = m_Fn.Select(m_Fn.Fcmp(FPred::Ogt, k_X, k_Hi), k_Hi, k_X);
        return m_Fn.Select(m_Fn.Fcmp(FPred::Olt, k_X, k_Lo), k_Lo, k_Upper);
    }
    if (k_Op == "to_radians" || k_Op == "to_degrees")
    {
        // One rounding of the exact product by the CR constant (Rust: x * (PI / 180)).
        constexpr double k_PiOver180 = 0.017453292519943295;
        constexpr double k_D180OverPi = 57.29577951308232;
        return m_Fn.Binary(BinOp::FMul, k_X, k_Constant(k_Op == "to_radians" ? k_PiOver180 : k_D180OverPi));
    }
    static const std::map<std::string, std::string, std::less<>> k_Libm{
        {"cbrt", "cbrt"},   {"exp", "exp"},     {"exp2", "exp2"},   {"exp_m1", "expm1"}, {"ln", "log"},
        {"log2", "log2"},   {"log10", "log10"}, {"ln_1p", "log1p"}, {"sin", "sin"},      {"cos", "cos"},
        {"tan", "tan"},     {"asin", "asin"},   {"acos", "acos"},   {"atan", "atan"},    {"sinh", "sinh"},
        {"cosh", "cosh"},   {"tanh", "tanh"},   {"asinh", "asinh"}, {"acosh", "acosh"},  {"atanh", "atanh"},
        {"hypot", "hypot"}, {"powf", "pow"},    {"atan2", "atan2"},
    };
    if (const auto k_Found = k_Libm.find(k_Op); k_Found != k_Libm.end())
    {
        if (e.m_Args.size() == 2)
        {
            return k_Runtime(k_Found->second, {k_X, k_Operand(1)});
        }
        return k_Runtime(k_Found->second, {k_X});
    }
    if (k_Op == "powi")
    {
        // `powi` = CR pow (not llvm.powi): n -> T (exact for f64; f32 exact for |n| <= 2^24).
        return k_Runtime("pow", {k_X, m_Fn.Cast(CastOp::SIToFP, k_Operand(1), k_It)});
    }
    FailInternal("internal error: unknown float method " + std::string(k_Op));
    return {};
}
// `x.sin_cos()`: agni_math_sincos{f}(x, &out.0, &out.1) straight into the destination tuple.
void Backend::FloatSinCos(const Expr& e, const Addr& dest)
{
    const bool k_F32 = e.m_CastType->m_Name == "f32";
    const auto k_X = Expression(*e.m_Args[0]);
    const auto& callee = m_Module.LookupCallee(k_F32 ? "agni_math_sincosf" : "agni_math_sincos");
    const auto k_SinOut = m_Fn.Field(dest, 0).Value(m_Types);
    const auto k_CosOut = m_Fn.Field(dest, 1).Value(m_Types);
    m_Fn.Call(callee, {k_X, k_SinOut, k_CosOut});
}
auto Backend::IntMethod(const Expr& e) -> Value
{
    const std::string_view k_Op = std::string_view(e.m_Text).substr(std::string_view("int.").size());
    const Type& t = e.m_CastType;
    const IrType k_It = Ir(t);
    const unsigned k_Width = static_cast<unsigned>(t.Bits());
    const auto k_Unary = [&](const char* name, const Value& x)
    {
        const auto& callee =
            m_Module.Intrinsic({std::string("llvm.") + name + "." + k_It.Text(), k_It, {k_It}, {{}}, {}});
        return m_Fn.Call(callee, {x}).value_or(Value{});
    };
    const auto k_Zeros = [&](const char* name, const Value& x)
    {
        // `is_zero_poison` false: the bit width for zero (spec rule 6).
        const auto& callee = m_Module.Intrinsic(
            {std::string("llvm.") + name + "." + k_It.Text(), k_It, {k_It, m_Types.I1()}, {{}, {}}, {}});
        return m_Fn.Call(callee, {x, m_Fn.Boolean(false)}).value_or(Value{});
    };
    // bswap needs whole 16-bit multiples: one byte swaps to itself.
    const auto k_Swap = [&](const Value& x)
    {
        return k_Width == 8 ? x : k_Unary("bswap", x);
    };
    const auto k_ToU32 = [&](const Value& x)
    {
        return k_Width == 32  ? x
               : k_Width < 32 ? m_Fn.Cast(CastOp::Zext, x, m_Types.I32())
                              : m_Fn.Cast(CastOp::Trunc, x, m_Types.I32());
    };
    if (k_Op.starts_with("from_") && k_Op.ends_with("_bytes"))
    {
        // The array's bytes reread as T (little-endian targets: ne = le).
        const auto& bytes = *e.m_Args[0];
        const auto k_Slot = Scratch(bytes.m_Type);
        if (Memory(bytes.m_Type))
        {
            Into(bytes, k_Slot);
        }
        else
        {
            m_Fn.Store(Expression(bytes), k_Slot);
        }
        Consume(bytes);
        const auto k_Value = m_Fn.RawLoad(k_It, k_Slot.Value(m_Types), 1, false);
        return k_Op == "from_be_bytes" ? k_Swap(k_Value) : k_Value;
    }
    const auto k_X = Expression(*e.m_Args[0]);
    if (k_Op.starts_with("to_") && k_Op.ends_with("_bytes"))
    {
        const auto k_Slot = Scratch(t);
        m_Fn.Store(k_Op == "to_be_bytes" ? k_Swap(k_X) : k_X, k_Slot);
        return m_Fn.RawLoad(Ir(e.m_Type), k_Slot.Value(m_Types), 1, false);
    }
    if (k_Op == "count_ones" || k_Op == "count_zeros")
    {
        const auto k_Ones = k_Unary("ctpop", k_X);
        return k_ToU32(k_Op == "count_ones"
                           ? k_Ones
                           : m_Fn.Binary(BinOp::Sub, m_Fn.Integer(k_It, std::to_string(k_Width)), k_Ones));
    }
    if (k_Op == "leading_zeros" || k_Op == "trailing_zeros")
    {
        return k_ToU32(k_Zeros(k_Op == "leading_zeros" ? "ctlz" : "cttz", k_X));
    }
    if (k_Op == "rotate_left" || k_Op == "rotate_right")
    {
        // fshl / fshr take the count modulo the width (n is u32, the width a power of two).
        auto n = Expression(*e.m_Args[1]);
        n = k_Width == 32 ? n : k_Width < 32 ? m_Fn.Cast(CastOp::Trunc, n, k_It) : m_Fn.Cast(CastOp::Zext, n, k_It);
        const auto& callee =
            m_Module.Intrinsic({std::string(k_Op == "rotate_left" ? "llvm.fshl." : "llvm.fshr.") + k_It.Text(),
                                k_It,
                                {k_It, k_It, k_It},
                                {{}, {}, {}},
                                {}});
        return m_Fn.Call(callee, {k_X, k_X, n}).value_or(Value{});
    }
    if (k_Op == "swap_bytes" || k_Op == "to_be" || k_Op == "from_be")
    {
        return k_Swap(k_X);
    }
    if (k_Op == "to_le" || k_Op == "from_le")
    {
        return k_X;
    }
    if (k_Op == "reverse_bits")
    {
        return k_Unary("bitreverse", k_X);
    }
    if (k_Op == "is_power_of_two")
    {
        return m_Fn.Icmp(Pred::Eq, k_Unary("ctpop", k_X), m_Fn.Integer(k_It, "1"));
    }
    // next_power_of_two: 1 for x <= 1, else 1 << (width - ctlz(x - 1)); P0001 when that
    // shift is the full width (the power does not fit). The unselected shl may be poison.
    const auto k_One = m_Fn.Integer(k_It, "1");
    const auto k_Small = m_Fn.Icmp(Pred::Ule, k_X, k_One);
    const auto k_Lz = k_Zeros("ctlz", m_Fn.Binary(BinOp::Sub, k_X, k_One));
    const auto k_Zero = m_Fn.Integer(k_It, "0");
    Guard(m_Fn.Binary(BinOp::And, m_Fn.Icmp(Pred::Eq, k_Lz, k_Zero), m_Fn.Icmp(Pred::Ne, k_Small, m_Fn.Boolean(true))),
          "P0001", e.m_Span);
    const auto k_Shift = m_Fn.Binary(BinOp::Sub, m_Fn.Integer(k_It, std::to_string(k_Width)), k_Lz);
    return m_Fn.Select(k_Small, k_One, m_Fn.Binary(BinOp::Shl, k_One, k_Shift));
}
} // namespace Agni::Lowering
