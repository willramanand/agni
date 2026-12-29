#include "lowering/RangeProof.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "model/Type.hpp"

namespace
{

using namespace Agni;
using namespace Agni::Lowering;

void Check(bool cond, const std::string& msg)
{
    if (!cond)
    {
        std::fprintf(stderr, "RangeProofTests FAIL: %s\n", msg.c_str());
        std::exit(1);
    }
}

void TestBytePairDotProductMath()
{
    const Type k_U8{"u8"};
    const Type k_I32{"i32"};
    const IntInterval k_Byte = IntInterval::ForType(k_U8);
    Check(k_Byte.IsBounded() && k_Byte.m_Lo == Wide{0} && k_Byte.m_Hi == Wide{255}, "u8 range [0, 255]");

    const IntInterval k_Widen = IntervalWiden(k_Byte, k_U8, k_I32);
    Check(k_Widen.IsBounded() && k_Widen.m_Lo == Wide{0} && k_Widen.m_Hi == Wide{255},
          "widen u8->i32 preserves [0,255]");

    const IntInterval k_Prod = IntervalMul(k_Widen, k_Widen);
    Check(k_Prod.IsBounded() && k_Prod.m_Lo == Wide{0} && k_Prod.m_Hi == Wide{65025}, "u8*u8 in [0, 65025]");
    Check(IntervalFitsInType(k_Prod, k_I32), "65025 fits i32");
    Check(!IntervalFitsInType(k_Prod, k_U8), "byte multiply before widening must NOT fit u8");

    // Exhaustive check over all 65,536 (u8, u8) pairs.
    for (int a = 0; a <= 255; ++a)
    {
        for (int b = 0; b <= 255; ++b)
        {
            const int64_t k_P = static_cast<int64_t>(a) * static_cast<int64_t>(b);
            Check(Wide{k_P} >= k_Prod.m_Lo && Wide{k_P} <= k_Prod.m_Hi, "exhaustive pair containment");
        }
    }

    // I06.2 exact numbers: 256 byte products -> 16,646,400; max safe count from 0 in i32 == 33,025!
    const IntInterval k_Zero = IntInterval::Exact(Wide{0});
    const IntInterval k_Prefix256 = CountedReductionPrefixRange(k_Zero, k_Prod, 256);
    Check(k_Prefix256.IsBounded() && k_Prefix256.m_Lo == Wide{0} && k_Prefix256.m_Hi == Wide{16646400},
          "256 byte products max sum must be 16,646,400");
    Check(IntervalFitsInType(k_Prefix256, k_I32), "256-element sum fits i32");

    const auto k_MaxCount = MaxSafeNonNegativeReductionCount(k_Zero, k_Prod, k_I32);
    Check(k_MaxCount.has_value() && *k_MaxCount == 33025ULL, "exact max safe i32 count for u8*u8 must be 33025");

    const IntInterval k_Prefix33025 = CountedReductionPrefixRange(k_Zero, k_Prod, 33025);
    const IntInterval k_Prefix33026 = CountedReductionPrefixRange(k_Zero, k_Prod, 33026);
    Check(IntervalFitsInType(k_Prefix33025, k_I32), "33025 must fit i32");
    Check(!IntervalFitsInType(k_Prefix33026, k_I32), "33026 must NOT fit i32 (overflows i32::MAX)");

    // Nonzero initial value must tighten max safe count!
    const IntInterval k_NonZero = IntInterval::Exact(Wide{2147483647 - 65025});
    const auto k_Tight = MaxSafeNonNegativeReductionCount(k_NonZero, k_Prod, k_I32);
    Check(k_Tight.has_value() && *k_Tight == 1ULL, "near-limit nonzero init allows only 1 iteration");

    // Negative term must be rejected for nonnegative reduction optimization!
    const IntInterval k_SignedTerm = IntInterval::Range(Wide{-10}, Wide{10});
    Check(!MaxSafeNonNegativeReductionCount(k_Zero, k_SignedTerm, k_I32).has_value(),
          "mixed-sign term must be rejected");
}

void TestLatticeLawsAndSub()
{
    const IntInterval k_A = IntInterval::Range(Wide{-5}, Wide{10});
    const IntInterval k_B = IntInterval::Range(Wide{2}, Wide{7});
    const IntInterval k_Sum = IntervalAdd(k_A, k_B);
    Check(k_Sum.m_Lo == Wide{-3} && k_Sum.m_Hi == Wide{17}, "add [-5,10]+[2,7]=[-3,17]");
    const IntInterval k_Diff = IntervalSub(k_A, k_B);
    Check(k_Diff.m_Lo == Wide{-12} && k_Diff.m_Hi == Wide{8}, "sub [-5,10]-[2,7]=[-12,8]");
    const IntInterval k_Prod = IntervalMul(k_A, IntInterval::Range(Wide{-3}, Wide{4}));
    Check(k_Prod.m_Lo == Wide{-30} && k_Prod.m_Hi == Wide{40}, "mul [-5,10]*[-3,4]=[-30,40]");
    const IntInterval k_Joined = IntervalJoin(IntInterval::Bottom(), k_A);
    Check(k_Joined.IsBounded() && k_Joined.m_Lo == Wide{-5} && k_Joined.m_Hi == Wide{10}, "join(bot, A) == A");
    const IntInterval k_Disjoint =
        IntervalIntersect(IntInterval::Range(Wide{0}, Wide{3}), IntInterval::Range(Wide{5}, Wide{8}));
    Check(k_Disjoint.IsBottom(), "disjoint intersection must be Bottom");
}

} // namespace

auto main() -> int
{
    TestBytePairDotProductMath();
    TestLatticeLawsAndSub();
    std::printf("RangeProofTests PASS\n");
    return 0;
}
