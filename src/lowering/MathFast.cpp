// H7.8 (D-H7.11): `std::math::fast` and the per-lane correctly-rounded Simd methods.
//
// Fast functions are compiler builtins over `f32` / `Simd<f32, N>`: one inline sequence of IEEE
// `fadd` / `fmul` / `fdiv`, compares, selects and integer bit tricks, written once over a
// scalar-or-vector Value. No FMA, no contraction, no table lookups, no libm: the same bits on
// every target, and a lane of a Simd result equals the scalar result on that lane. Polynomials
// are the Cephes single-precision ones (Moshier, public domain via netlib), with Cody-Waite
// reductions; the documented error bounds live in stdlib/std/math/fast.agni.
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
// Scalar-or-vector f32 helpers over one Value shape (`<N x float>` or `float`).
struct Lanes
{
    FunctionBuilder& m_Fn;
    IrTypes& m_Types;
    class IrType m_F;                           // float / <N x float>
    class IrType m_I;                           // i32 / <N x i32>
    uint64_t m_Lanes = 0;                       // 0 = scalar
    std::function<Value(const Value&)> m_Trunc; // Backend::float_rounding("trunc", x)

    [[nodiscard]]
    auto C(double value) const -> Value
    {
        const auto k_K =
            m_Fn.FloatingConstant(m_Types.F32(), FloatingBits(static_cast<double>(static_cast<float>(value))));
        return m_Lanes ? m_Fn.Splat(k_K, m_Lanes) : k_K;
    }
    [[nodiscard]]
    auto Ci(long long value) const -> Value
    {
        const auto k_K = m_Fn.Integer(m_Types.I32(), std::to_string(value));
        return m_Lanes ? m_Fn.Splat(k_K, m_Lanes) : k_K;
    }
    [[nodiscard]]
    auto Add(const Value& a, const Value& b) const -> Value
    {
        return m_Fn.Binary(BinOp::FAdd, a, b);
    }
    [[nodiscard]]
    auto Sub(const Value& a, const Value& b) const -> Value
    {
        return m_Fn.Binary(BinOp::FSub, a, b);
    }
    [[nodiscard]]
    auto Mul(const Value& a, const Value& b) const -> Value
    {
        return m_Fn.Binary(BinOp::FMul, a, b);
    }
    [[nodiscard]]
    auto Div(const Value& a, const Value& b) const -> Value
    {
        return m_Fn.Binary(BinOp::FDiv, a, b);
    }
    [[nodiscard]]
    auto Bits(const Value& x) const -> Value
    {
        return m_Fn.Cast(CastOp::Bitcast, x, m_I);
    }
    [[nodiscard]]
    auto FromBits(const Value& x) const -> Value
    {
        return m_Fn.Cast(CastOp::Bitcast, x, m_F);
    }
    [[nodiscard]]
    auto Intrinsic(const std::string& name, const std::vector<Value>& args) const -> Value
    {
        return m_Fn.IntrinsicCall("llvm." + name + "." + IntrinsicSuffix(m_F), m_F, args);
    }
    [[nodiscard]]
    auto Abs(const Value& x) const -> Value
    {
        return Intrinsic("fabs", {x});
    }
    [[nodiscard]]
    auto Copysign(const Value& x, const Value& sign) const -> Value
    {
        return Intrinsic("copysign", {x, sign});
    }
    // Horner, highest coefficient first: ((c0 x + c1) x + c2) ..
    [[nodiscard]]
    auto Horner(const Value& x, std::initializer_list<double> coefficients) const -> Value
    {
        auto it = coefficients.begin();
        Value r = C(*it);
        for (++it; it != coefficients.end(); ++it)
        {
            r = Add(Mul(r, x), C(*it));
        }
        return r;
    }
    // Estrin, highest coefficient first: pairs (c[k-1] x + c[k]) then x^2, x^4 .. combine them,
    // so the long log / exp / tan polynomials are a short dependency chain (latency bound
    // loops), not a degree-long Horner chain. Fixed evaluation order: same bits everywhere.
    [[nodiscard]]
    auto Estrin(const Value& x, std::initializer_list<double> coefficients) const -> Value
    {
        std::vector<Value> terms; // lowest degree first
        const std::vector<double> k_CHigh(coefficients);
        std::vector<double> low(k_CHigh.rbegin(), k_CHigh.rend());
        for (size_t k = 0; k < low.size(); k += 2)
        {
            terms.push_back(k + 1 < low.size() ? Add(C(low[k]), Mul(C(low[k + 1]), x)) : C(low[k]));
        }
        Value power = Mul(x, x);
        while (terms.size() > 1)
        {
            std::vector<Value> next;
            for (size_t k = 0; k < terms.size(); k += 2)
            {
                next.push_back(k + 1 < terms.size() ? Add(terms[k], Mul(terms[k + 1], power)) : terms[k]);
            }
            terms = std::move(next);
            if (terms.size() > 1)
            {
                power = Mul(power, power);
            }
        }
        return terms[0];
    }
    // Round to nearest integer through the 1.5 * 2^23 shifter (|x| < 2^22): the float and,
    // in the shifted value's low mantissa bits, the two's complement integer.
    [[nodiscard]]
    auto RoundInt(const Value& x) const -> std::pair<Value, Value>
    {
        constexpr double k_Shifter = 12582912.0; // 0x1.8p23
        const auto k_T = Add(x, C(k_Shifter));
        return {Sub(k_T, C(k_Shifter)), m_Fn.Binary(BinOp::Sub, Bits(k_T), Ci(0x4B400000))};
    }
    // 2^n for n in [-151, 129] as two normal factors: (y * 2^(n >> 1)) * 2^(n - (n >> 1)) has
    // one rounding (the first product is exact), so subnormal results round once.
    [[nodiscard]]
    auto Scale(const Value& y, const Value& n) const -> Value
    {
        const auto k_Half = m_Fn.Binary(BinOp::AShr, n, Ci(1));
        const auto k_Rest = m_Fn.Binary(BinOp::Sub, n, k_Half);
        const auto k_Power = [&](const Value& k)
        {
            return FromBits(m_Fn.Binary(BinOp::Shl, m_Fn.Binary(BinOp::Add, k, Ci(127)), Ci(23)));
        };
        return Mul(Mul(y, k_Power(k_Half)), k_Power(k_Rest));
    }
    // `x` clamped to [lo, hi]; NaN stays NaN.
    [[nodiscard]]
    auto Clamp(const Value& x, double lo, double hi) const -> Value
    {
        const auto k_Upper = m_Fn.Select(m_Fn.Fcmp(FPred::Ogt, x, C(hi)), C(hi), x);
        return m_Fn.Select(m_Fn.Fcmp(FPred::Olt, k_Upper, C(lo)), C(lo), k_Upper);
    }
    [[nodiscard]]
    auto Flip(const Value& x, const Value& signBits) const -> Value
    {
        return FromBits(m_Fn.Binary(BinOp::Xor, Bits(x), signBits));
    }

    // sin / cos: k = round(x * 2/pi), y = x - k pi/2 in three parts (k * P1 exact for |k| <
    // 2^16), quadrant q = k & 3.
    struct Reduced
    {
        Value m_Y, m_Z, m_Q;
    };
    [[nodiscard]]
    auto ReduceHalfPi(const Value& x) const -> Reduced
    {
        const auto [k_K, k_Q] = RoundInt(Mul(x, C(0.636619772367581343)));
        auto y = Sub(x, Mul(k_K, C(1.5703125)));
        y = Sub(y, Mul(k_K, C(4.837512969970703125e-4)));
        y = Sub(y, Mul(k_K, C(7.54978995489188216e-8)));
        return {y, Mul(y, y), k_Q};
    }
    [[nodiscard]]
    auto SinPoly(const Reduced& r) const -> Value
    {
        const auto k_P = Horner(r.m_Z, {-1.9515295891e-4, 8.3321608736e-3, -1.6666654611e-1});
        return KeepZero(r.m_Y, Add(Mul(Mul(k_P, r.m_Z), r.m_Y), r.m_Y));
    }
    // y + y^3 P rounds -0 to +0: keep a zero y (and its sign) as is.
    [[nodiscard]]
    auto KeepZero(const Value& y, const Value& odd) const -> Value
    {
        return m_Fn.Select(m_Fn.Fcmp(FPred::Oeq, y, C(0.0)), y, odd);
    }
    [[nodiscard]]
    auto CosPoly(const Reduced& r) const -> Value
    {
        const auto k_P = Horner(r.m_Z, {2.443315711809948e-5, -1.388731625493765e-3, 4.166664568298827e-2});
        return Add(Sub(Mul(Mul(k_P, r.m_Z), r.m_Z), Mul(C(0.5), r.m_Z)), C(1.0));
    }
    // q = 0..3: sin = s, c, -s, -c; cos = c, -s, -c, s.
    [[nodiscard]]
    auto Quadrant(const Reduced& r, const Value& s, const Value& co, bool cosine) const -> Value
    {
        const auto k_Odd = m_Fn.Icmp(Pred::Ne, m_Fn.Binary(BinOp::And, r.m_Q, Ci(1)), Ci(0));
        const auto k_V = cosine ? m_Fn.Select(k_Odd, s, co) : m_Fn.Select(k_Odd, co, s);
        const auto k_Q = cosine ? m_Fn.Binary(BinOp::Add, r.m_Q, Ci(1)) : r.m_Q;
        return Flip(k_V, m_Fn.Binary(BinOp::Shl, m_Fn.Binary(BinOp::And, k_Q, Ci(2)), Ci(30)));
    }
    [[nodiscard]]
    auto Sin(const Value& x) const -> Value
    {
        const auto k_R = ReduceHalfPi(x);
        return Quadrant(k_R, SinPoly(k_R), CosPoly(k_R), false);
    }
    [[nodiscard]]
    auto Cos(const Value& x) const -> Value
    {
        const auto k_R = ReduceHalfPi(x);
        return Quadrant(k_R, SinPoly(k_R), CosPoly(k_R), true);
    }
    [[nodiscard]]
    auto Tan(const Value& x) const -> Value
    {
        const auto k_R = ReduceHalfPi(x);
        const auto k_P = Estrin(k_R.m_Z, {9.38540185543e-3, 3.11992232697e-3, 2.44301354525e-2, 5.34112807005e-2,
                                          1.33387994085e-1, 3.33331568548e-1});
        const auto k_T = KeepZero(k_R.m_Y, Add(Mul(Mul(k_P, k_R.m_Z), k_R.m_Y), k_R.m_Y));
        const auto k_Odd = m_Fn.Icmp(Pred::Ne, m_Fn.Binary(BinOp::And, k_R.m_Q, Ci(1)), Ci(0));
        return m_Fn.Select(k_Odd, Div(C(-1.0), k_T), k_T);
    }
    // atan of a >= 0 (or NaN): reduce by tan(3pi/8) / tan(pi/8), then the odd polynomial.
    [[nodiscard]]
    auto AtanPositive(const Value& a) const -> Value
    {
        const auto k_Big = m_Fn.Fcmp(FPred::Ogt, a, C(2.414213562373095));
        const auto k_Mid = m_Fn.Fcmp(FPred::Ogt, a, C(0.4142135623730950));
        const auto k_Xr =
            m_Fn.Select(k_Big, Div(C(-1.0), a), m_Fn.Select(k_Mid, Div(Sub(a, C(1.0)), Add(a, C(1.0))), a));
        const auto k_Base =
            m_Fn.Select(k_Big, C(1.5707963267948966), m_Fn.Select(k_Mid, C(0.7853981633974483), C(0.0)));
        const auto k_Z = Mul(k_Xr, k_Xr);
        const auto k_P = Horner(k_Z, {8.05374449538e-2, -1.38776856032e-1, 1.99777106478e-1, -3.33329491539e-1});
        return Add(k_Base, Add(Mul(Mul(k_P, k_Z), k_Xr), k_Xr));
    }
    [[nodiscard]]
    auto Atan(const Value& x) const -> Value
    {
        return Copysign(AtanPositive(Abs(x)), x);
    }
    [[nodiscard]]
    auto Atan2(const Value& y, const Value& x) const -> Value
    {
        const auto k_Ax = Abs(x);
        const auto k_Ay = Abs(y);
        const auto k_Steep = m_Fn.Fcmp(FPred::Ogt, k_Ay, k_Ax);
        auto t = Div(m_Fn.Select(k_Steep, k_Ax, k_Ay), m_Fn.Select(k_Steep, k_Ay, k_Ax));
        // 0 / 0 -> 0 (+-0 or +-pi by the signs), inf / inf -> 1 (pi/4 multiples).
        const auto k_Zero =
            m_Fn.Binary(BinOp::And, m_Fn.Fcmp(FPred::Oeq, k_Ax, C(0.0)), m_Fn.Fcmp(FPred::Oeq, k_Ay, C(0.0)));
        const auto k_Inf = C(std::numeric_limits<double>::infinity());
        const auto k_BothInf =
            m_Fn.Binary(BinOp::And, m_Fn.Fcmp(FPred::Oeq, k_Ax, k_Inf), m_Fn.Fcmp(FPred::Oeq, k_Ay, k_Inf));
        t = m_Fn.Select(k_Zero, C(0.0), m_Fn.Select(k_BothInf, C(1.0), t));
        auto a = AtanPositive(t);
        a = m_Fn.Select(k_Steep, Sub(C(1.5707963267948966), a), a);
        const auto k_NegativeX = m_Fn.Icmp(Pred::Slt, Bits(x), Ci(0));
        a = m_Fn.Select(k_NegativeX, Sub(C(3.14159265358979323846), a), a);
        return Copysign(a, y);
    }
    [[nodiscard]]
    auto Exp(const Value& x) const -> Value
    {
        const auto k_Xc = Clamp(x, -104.0, 89.0);
        const auto [k_K, k_N] = RoundInt(Mul(k_Xc, C(1.44269504088896341)));
        auto g = Sub(k_Xc, Mul(k_K, C(0.693359375)));
        g = Sub(g, Mul(k_K, C(-2.12194440e-4)));
        const auto k_P = Estrin(
            g, {1.9875691500e-4, 1.3981999507e-3, 8.3334519073e-3, 4.1665795894e-2, 1.6666665459e-1, 5.0000001201e-1});
        const auto k_Y = Add(Add(Mul(k_P, Mul(g, g)), g), C(1.0));
        return Scale(k_Y, k_N);
    }
    [[nodiscard]]
    auto Exp2(const Value& x) const -> Value
    {
        const auto k_Xc = Clamp(x, -151.0, 129.0);
        const auto [k_K, k_N] = RoundInt(k_Xc);
        const auto k_G = Sub(k_Xc, k_K); // exact
        const auto k_P = Estrin(k_G, {1.535336188319500e-4, 1.339887440266574e-3, 9.618437357674640e-3,
                                      5.550332471162809e-2, 2.402264791363012e-1, 6.931472028550421e-1});
        return Scale(Add(Mul(k_P, k_G), C(1.0)), k_N);
    }
    // x = 2^e * (1 + m), m in [sqrt(1/2) - 1, sqrt(2) - 1): the shared log reduction (subnormal
    // x scaled by 2^23 first) and the Cephes logf polynomial term y = m^3 P(m).
    struct Log
    {
        Value m_M, m_Z, m_E, m_Y;
    };
    [[nodiscard]]
    auto LogReduce(const Value& x) const -> Log
    {
        const auto k_Tiny = m_Fn.Fcmp(FPred::Olt, x, C(1.1754943508222875e-38));
        const auto k_Xs = m_Fn.Select(k_Tiny, Mul(x, C(8388608.0)), x);
        const auto k_B = Bits(k_Xs);
        auto e =
            m_Fn.Binary(BinOp::Sub, m_Fn.Binary(BinOp::And, m_Fn.Binary(BinOp::LShr, k_B, Ci(23)), Ci(255)), Ci(126));
        e = m_Fn.Binary(BinOp::Sub, e, m_Fn.Select(k_Tiny, Ci(23), Ci(0)));
        auto m = FromBits(m_Fn.Binary(BinOp::Or, m_Fn.Binary(BinOp::And, k_B, Ci(0x007FFFFF)), Ci(0x3F000000)));
        const auto k_Small = m_Fn.Fcmp(FPred::Olt, m, C(0.707106781186547524));
        e = m_Fn.Binary(BinOp::Sub, e, m_Fn.Select(k_Small, Ci(1), Ci(0)));
        m = Sub(m_Fn.Select(k_Small, Add(m, m), m), C(1.0));
        const auto k_Z = Mul(m, m);
        const auto k_P =
            Estrin(m, {7.0376836292e-2, -1.1514610310e-1, 1.1676998740e-1, -1.2420140846e-1, 1.4249322787e-1,
                       -1.6668057665e-1, 2.0000714765e-1, -2.4999993993e-1, 3.3333331174e-1});
        return {m, k_Z, m_Fn.Cast(CastOp::SIToFP, e, m_F), Mul(Mul(k_P, m), k_Z)};
    }
    // ln / log2 edge values: x < 0 -> NaN, 0 -> -inf, +inf -> +inf, NaN -> x.
    [[nodiscard]]
    auto LogEdges(const Value& x, Value r) const -> Value
    {
        const auto k_Inf = C(std::numeric_limits<double>::infinity());
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Oeq, x, k_Inf), k_Inf, r);
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Oeq, x, C(0.0)), C(-std::numeric_limits<double>::infinity()), r);
        r = m_Fn.Select(m_Fn.Fcmp(FPred::Olt, x, C(0.0)), C(std::numeric_limits<double>::quiet_NaN()), r);
        return m_Fn.Select(m_Fn.Fcmp(FPred::Uno, x, x), x, r);
    }
    [[nodiscard]]
    auto Ln(const Value& x) const -> Value
    {
        const auto k_L = LogReduce(x);
        auto y = Add(k_L.m_Y, Mul(C(-2.12194440e-4), k_L.m_E));
        y = Sub(y, Mul(C(0.5), k_L.m_Z));
        return LogEdges(x, Add(Add(k_L.m_M, y), Mul(C(0.693359375), k_L.m_E)));
    }
    [[nodiscard]]
    auto Log2(const Value& x) const -> Value
    {
        const auto k_L = LogReduce(x);
        const auto k_Y = Sub(k_L.m_Y, Mul(C(0.5), k_L.m_Z));
        constexpr double k_Log2ea = 0.44269504088896340736; // log2(e) - 1
        auto r = Mul(k_L.m_M, C(k_Log2ea));
        r = Add(r, Mul(k_Y, C(k_Log2ea)));
        r = Add(Add(Add(r, k_Y), k_L.m_M), k_L.m_E);
        return LogEdges(x, r);
    }
    // pow = exp2(y log2 |x|); x < 0 needs an integer y (odd y negates), else NaN; y = 0 or
    // x = 1 -> 1; |x| = 1 with y = +-inf -> 1 (IEEE 754 pow).
    [[nodiscard]]
    auto Pow(const Value& x, const Value& y) const -> Value
    {
        const auto k_Ax = Abs(x);
        auto r = Exp2(Mul(y, Log2(k_Ax)));
        const auto k_Integral = m_Fn.Fcmp(FPred::Oeq, m_Trunc(y), y);
        const auto k_Half = Mul(y, C(0.5));
        const auto k_Odd = m_Fn.Binary(BinOp::And, k_Integral, m_Fn.Fcmp(FPred::Une, m_Trunc(k_Half), k_Half));
        const auto k_Negative = m_Fn.Icmp(Pred::Slt, Bits(x), Ci(0));
        r = m_Fn.Select(m_Fn.Binary(BinOp::And, k_Negative, k_Odd), Flip(r, Ci(INT32_MIN)), r);
        const auto k_Lt0 = m_Fn.Fcmp(FPred::Olt, x, C(0.0));
        const auto k_Fractional = m_Fn.Fcmp(FPred::Une, m_Trunc(y), y);
        // -inf with a non-integer y is not NaN: +inf for y > 0, +0 for y < 0, which
        // exp2(y log2 inf) already gives.
        const auto k_Inf = C(std::numeric_limits<double>::infinity());
        const auto k_FiniteLt0 =
            m_Fn.Binary(BinOp::And, k_Lt0, m_Fn.Fcmp(FPred::Ogt, x, C(-std::numeric_limits<double>::infinity())));
        r = m_Fn.Select(m_Fn.Binary(BinOp::And, k_FiniteLt0, k_Fractional), C(std::numeric_limits<double>::quiet_NaN()),
                        r);
        const auto k_One = m_Fn.Binary(BinOp::Or, m_Fn.Fcmp(FPred::Oeq, y, C(0.0)), m_Fn.Fcmp(FPred::Oeq, x, C(1.0)));
        const auto k_UnitInf =
            m_Fn.Binary(BinOp::And, m_Fn.Fcmp(FPred::Oeq, k_Ax, C(1.0)), m_Fn.Fcmp(FPred::Oeq, Abs(y), k_Inf));
        return m_Fn.Select(m_Fn.Binary(BinOp::Or, k_One, k_UnitInf), C(1.0), r);
    }
};
} // namespace

auto Backend::FastMath(const Expr& e, Value* cosine) -> Value
{
    const std::string_view k_Op = std::string_view(e.m_Text).substr(std::string_view("fast.").size());
    const Type& t = e.m_CastType;
    const uint64_t k_N = t.Simd() ? t.m_Length : 0;
    const Lanes k_L{m_Fn,
                    m_Types,
                    Ir(t),
                    k_N ? m_Types.Vector(k_N, m_Types.I32()) : m_Types.I32(),
                    k_N,
                    [this](const Value& v)
                    {
                        return FloatRounding("trunc", v);
                    }};
    const auto k_X = Expression(*e.m_Args[0]);
    if (k_Op == "sin_cos")
    {
        const auto k_R = k_L.ReduceHalfPi(k_X);
        const auto k_S = k_L.SinPoly(k_R);
        const auto k_Co = k_L.CosPoly(k_R);
        *cosine = k_L.Quadrant(k_R, k_S, k_Co, true);
        return k_L.Quadrant(k_R, k_S, k_Co, false);
    }
    if (k_Op == "sin")
    {
        return k_L.Sin(k_X);
    }
    if (k_Op == "cos")
    {
        return k_L.Cos(k_X);
    }
    if (k_Op == "tan")
    {
        return k_L.Tan(k_X);
    }
    if (k_Op == "atan")
    {
        return k_L.Atan(k_X);
    }
    if (k_Op == "exp")
    {
        return k_L.Exp(k_X);
    }
    if (k_Op == "exp2")
    {
        return k_L.Exp2(k_X);
    }
    if (k_Op == "ln")
    {
        return k_L.Ln(k_X);
    }
    if (k_Op == "log2")
    {
        return k_L.Log2(k_X);
    }
    if (k_Op == "rsqrt")
    {
        return k_L.Div(k_L.C(1.0), k_L.Intrinsic("sqrt", {k_X})); // two IEEE roundings, < 1 ulp
    }
    if (k_Op == "recip")
    {
        return k_L.Div(k_L.C(1.0), k_X); // one rounding: correctly rounded
    }
    const auto k_Y = Expression(*e.m_Args[1]);
    if (k_Op == "atan2")
    {
        return k_L.Atan2(k_X, k_Y);
    }
    if (k_Op == "pow")
    {
        return k_L.Pow(k_X, k_Y);
    }
    FailInternal("internal error: unknown fast math function " + std::string(k_Op));
    return {};
}
// `fast::sin_cos(x)`: (sin, cos) from one reduction, stored into the destination tuple.
void Backend::FastSinCos(const Expr& e, const Addr& dest)
{
    Value cosine;
    const auto k_Sine = FastMath(e, &cosine);
    m_Fn.Store(k_Sine, m_Fn.Field(dest, 0));
    m_Fn.Store(cosine, m_Fn.Field(dest, 1));
}
namespace
{
// Simd lane method -> libm base name (the `f` suffix added for f32 lanes).
auto LaneLibm() -> const std::map<std::string, std::string, std::less<>>&
{
    static const std::map<std::string, std::string, std::less<>> k_Libm{
        {"cbrt", "cbrt"},   {"exp", "exp"},     {"exp2", "exp2"},   {"exp_m1", "expm1"}, {"ln", "log"},
        {"log2", "log2"},   {"log10", "log10"}, {"ln_1p", "log1p"}, {"sin", "sin"},      {"cos", "cos"},
        {"tan", "tan"},     {"asin", "asin"},   {"acos", "acos"},   {"atan", "atan"},    {"sinh", "sinh"},
        {"cosh", "cosh"},   {"tanh", "tanh"},   {"asinh", "asinh"}, {"acosh", "acosh"},  {"atanh", "atanh"},
        {"hypot", "hypot"}, {"powf", "pow"},    {"atan2", "atan2"},
    };
    return k_Libm;
}
} // namespace
auto Backend::SimdLaneMathOp(std::string_view op) -> bool
{
    return LaneLibm().contains(op);
}
// H7.8: `v.sin()` .. on a float Simd = the scalar crux_math_* call per lane (D-H7.10 CR).
auto Backend::SimdLaneMath(const Expr& e, std::string_view op, const Value& v) -> Value
{
    const auto k_Found = LaneLibm().find(op);
    if (k_Found == LaneLibm().end())
    {
        FailInternal("internal error: unknown Simd lane math " + std::string(op));
        return {};
    }
    const Type& t = e.m_CastType;
    const bool k_F32 = *t.m_Element == Type{"f32"};
    const auto& callee = m_Module.LookupCallee("crux_math_" + k_Found->second + (k_F32 ? "f" : ""));
    const std::optional<Value> k_Other =
        e.m_Args.size() == 2 ? std::optional<Value>(Expression(*e.m_Args[1])) : std::nullopt;
    auto out = m_Fn.Poison(Ir(t));
    for (uint64_t i = 0; i < t.m_Length; ++i)
    {
        const auto k_Index = m_Fn.Integer(m_Types.I64(), std::to_string(i));
        std::vector<Arg> args{m_Fn.ExtractElement(v, k_Index)};
        if (k_Other)
        {
            args.emplace_back(m_Fn.ExtractElement(*k_Other, k_Index));
        }
        const auto k_Called = m_Fn.Call(callee, args);
        if (!k_Called || HasFailure())
        {
            return {};
        }
        out = m_Fn.InsertElement(out, *k_Called, k_Index);
    }
    return out;
}
} // namespace Agni::Lowering
