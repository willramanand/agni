#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "lowering/LoopProof.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

namespace Agni::Lowering
{

struct IntInterval
{
    enum class Kind : uint8_t
    {
        Bottom,
        Bounded,
        Top
    };

    Kind m_Kind = Kind::Top;
    Wide m_Lo{0};
    Wide m_Hi{0};

    [[nodiscard]]
    static auto Bottom() noexcept -> IntInterval
    {
        return {Kind::Bottom, Wide{0}, Wide{0}};
    }

    [[nodiscard]]
    static auto Top() noexcept -> IntInterval
    {
        return {Kind::Top, Wide{0}, Wide{0}};
    }

    [[nodiscard]]
    static auto Exact(Wide value) noexcept -> IntInterval
    {
        return {Kind::Bounded, value, value};
    }

    [[nodiscard]]
    static auto Range(Wide lo, Wide hi) noexcept -> IntInterval
    {
        if (lo > hi)
        {
            return Bottom();
        }
        return {Kind::Bounded, lo, hi};
    }

    [[nodiscard]]
    static auto ForType(const Type& type) noexcept -> IntInterval;

    [[nodiscard]]
    auto IsBottom() const noexcept -> bool
    {
        return m_Kind == Kind::Bottom;
    }

    [[nodiscard]]
    auto IsBounded() const noexcept -> bool
    {
        return m_Kind == Kind::Bounded;
    }

    [[nodiscard]]
    auto IsTop() const noexcept -> bool
    {
        return m_Kind == Kind::Top;
    }
};

[[nodiscard]]
auto IntervalAdd(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalSub(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalMul(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalWiden(const IntInterval& a, const Type& from, const Type& to) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalJoin(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalIntersect(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval;

[[nodiscard]]
auto IntervalFitsInType(const IntInterval& interval, const Type& targetType) noexcept -> bool;

[[nodiscard]]
auto CountedReductionPrefixRange(const IntInterval& init, const IntInterval& term, uint64_t maxCount) noexcept
    -> IntInterval;

// Computes the largest trip count N >= 0 such that for every 0 <= k <= N,
// init + k * term stays within targetType (for nonnegative term intervals).
[[nodiscard]]
auto MaxSafeNonNegativeReductionCount(const IntInterval& init, const IntInterval& term, const Type& targetType) noexcept
    -> std::optional<uint64_t>;

struct LoopRangeProof
{
    static constexpr size_t k_MaxAnalyzedExprs = 128;
    static constexpr size_t k_MaxTrackedValues = 8;

    bool m_Valid = false;
    bool m_StaticallyProven = false;
    bool m_NeedsTripCountGuard = false;
    uint64_t m_MaxSafeTripCount = 0;
    int m_AccumulatorSymbol = -1;
    IntInterval m_InitInterval = IntInterval::Top();
    IntInterval m_TermInterval = IntInterval::Top();
    IntInterval m_PrefixInterval = IntInterval::Top();
    size_t m_AnalyzedExprCount = 0;
    std::unordered_set<const Expr*> m_ProvenNoOverflowExprs;
    std::string m_RejectReason;
};

[[nodiscard]]
auto AnalyzeLoopRangeProof(const Stmt& loopStmt, const Function& fn, const LoopInductionProof& induction)
    -> LoopRangeProof;

} // namespace Agni::Lowering
