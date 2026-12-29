#include "lowering/RangeProof.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

namespace Agni::Lowering
{

namespace
{

auto WidePow2(unsigned shift) noexcept -> Wide
{
    using UWide = unsigned _BitInt(256);
    return static_cast<Wide>(UWide{1} << shift);
}

// Safe magnitude bound inside 256-bit Wide so intermediate arithmetic cannot wrap.
auto SafeWideLimit() noexcept -> Wide
{
    return WidePow2(200U);
}

auto WithinSafeWide(Wide v) noexcept -> bool
{
    const Wide k_Lim = SafeWideLimit();
    return v >= -k_Lim && v <= k_Lim;
}

auto TypeMinWide(const Type& type) noexcept -> std::optional<Wide>
{
    if (!type.Integer())
    {
        return std::nullopt;
    }
    const int k_Bits = type.Bits();
    if (k_Bits <= 0 || k_Bits > 128)
    {
        return std::nullopt;
    }
    if (!type.SignedInt())
    {
        return Wide{0};
    }
    return -WidePow2(static_cast<unsigned>(k_Bits - 1));
}

auto TypeMaxWide(const Type& type) noexcept -> std::optional<Wide>
{
    if (!type.Integer())
    {
        return std::nullopt;
    }
    const int k_Bits = type.Bits();
    if (k_Bits <= 0 || k_Bits > 128)
    {
        return std::nullopt;
    }
    if (!type.SignedInt())
    {
        return WidePow2(static_cast<unsigned>(k_Bits)) - Wide{1};
    }
    return WidePow2(static_cast<unsigned>(k_Bits - 1)) - Wide{1};
}

// Finds constant initializer for `symbol` if it is declared once before `loopStmt` and never
// mutated outside `loopStmt` (and never has its address taken).
struct InitFinder
{
    int m_Symbol = -1;
    const Stmt* m_TargetLoop = nullptr;
    bool m_ReachedLoop = false;
    bool m_Unsafe = false;
    std::optional<IntInterval> m_Init;

    void ScanExpr(const Expr& expr)
    {
        if (m_Unsafe)
        {
            return;
        }
        if ((expr.m_Kind == Expr::Kind::Borrow || expr.m_Kind == Expr::Kind::RawAddress) && !expr.m_Args.empty() &&
            expr.m_Args[0] != nullptr && expr.m_Args[0]->m_Kind == Expr::Kind::Name &&
            expr.m_Args[0]->m_Symbol == m_Symbol)
        {
            m_Unsafe = true;
            return;
        }
        for (const auto& arg : expr.m_Args)
        {
            if (arg != nullptr)
            {
                ScanExpr(*arg);
            }
        }
    }

    void ScanStmt(const Stmt& st)
    {
        if (m_Unsafe || m_ReachedLoop)
        {
            return;
        }
        if (&st == m_TargetLoop)
        {
            m_ReachedLoop = true;
            return;
        }
        if (st.m_Kind == Stmt::Kind::Binding && st.m_Symbol == m_Symbol)
        {
            if (st.m_Expr != nullptr && st.m_Expr->m_Kind == Expr::Kind::Integer &&
                static_cast<bool>(st.m_Expr->m_Constant))
            {
                m_Init = IntInterval::Exact(*st.m_Expr->m_Constant);
            }
            else
            {
                m_Init = IntInterval::Top();
            }
        }
        else if (st.m_Kind == Stmt::Kind::Assign && st.m_Place != nullptr && st.m_Place->m_Kind == Expr::Kind::Name &&
                 st.m_Place->m_Symbol == m_Symbol)
        {
            // Mutated before loop -> conservative unknown initial value.
            m_Init = IntInterval::Top();
        }
        if (st.m_Expr != nullptr)
        {
            ScanExpr(*st.m_Expr);
        }
        if (st.m_Condition != nullptr)
        {
            ScanExpr(*st.m_Condition);
        }
        if (st.m_Place != nullptr)
        {
            ScanExpr(*st.m_Place);
        }
        for (const auto& child : st.m_Statements)
        {
            if (child != nullptr)
            {
                ScanStmt(*child);
                if (m_ReachedLoop || m_Unsafe)
                {
                    return;
                }
            }
        }
        if (st.m_Init != nullptr)
        {
            ScanStmt(*st.m_Init);
        }
        if (st.m_Body != nullptr)
        {
            ScanStmt(*st.m_Body);
        }
        if (st.m_Otherwise != nullptr)
        {
            ScanStmt(*st.m_Otherwise);
        }
        if (st.m_Increment != nullptr)
        {
            ScanStmt(*st.m_Increment);
        }
    }
};

auto ExprHasUnsafeConstruct(const Expr& expr) -> bool
{
    if (expr.m_Kind == Expr::Kind::Call || expr.m_Kind == Expr::Kind::MethodCall ||
        expr.m_Kind == Expr::Kind::RawAddress || expr.m_Kind == Expr::Kind::PointerMethod ||
        expr.m_Kind == Expr::Kind::Borrow || expr.m_Kind == Expr::Kind::Await || expr.m_Kind == Expr::Kind::Try ||
        expr.m_Kind == Expr::Kind::New || expr.m_Kind == Expr::Kind::Match)
    {
        return true;
    }
    if (expr.m_Type.Floating())
    {
        return true;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ExprHasUnsafeConstruct(*arg))
        {
            return true;
        }
    }
    return false;
}

auto StmtHasDisallowedBodyConstruct(const Stmt& st) -> bool
{
    switch (st.m_Kind)
    {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    case Stmt::Kind::Match:
    case Stmt::Kind::Defer:
    case Stmt::Kind::ConstFor:
        return true;
    case Stmt::Kind::Block:
    case Stmt::Kind::Binding:
    case Stmt::Kind::Assign:
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        break;
    }
    if (st.m_Expr != nullptr && ExprHasUnsafeConstruct(*st.m_Expr))
    {
        return true;
    }
    if (st.m_Place != nullptr && ExprHasUnsafeConstruct(*st.m_Place))
    {
        return true;
    }
    for (const auto& child : st.m_Statements)
    {
        if (child != nullptr && StmtHasDisallowedBodyConstruct(*child))
        {
            return true;
        }
    }
    return false;
}

struct EvalContext
{
    const std::unordered_map<int, IntInterval>& m_LocalRanges;
    int m_AccumulatorSymbol = -1;
    size_t m_AnalyzedExprs = 0;
    bool m_BudgetExceeded = false;
    bool m_ReferencesAccumulator = false;
    std::vector<const Expr*> m_ProvenExprs;

    auto Eval(const Expr& expr) -> IntInterval
    {
        if (++m_AnalyzedExprs > LoopRangeProof::k_MaxAnalyzedExprs)
        {
            m_BudgetExceeded = true;
            return IntInterval::Top();
        }
        if (expr.m_Kind == Expr::Kind::Integer)
        {
            if (static_cast<bool>(expr.m_Constant))
            {
                return IntInterval::Exact(*expr.m_Constant);
            }
            return IntInterval::ForType(expr.m_Type);
        }
        if (expr.m_Kind == Expr::Kind::Name)
        {
            if (expr.m_LinkName.Empty() && expr.m_Symbol >= 0)
            {
                if (expr.m_Symbol == m_AccumulatorSymbol)
                {
                    m_ReferencesAccumulator = true;
                    return IntInterval::Top();
                }
                if (const auto k_It = m_LocalRanges.find(expr.m_Symbol); k_It != m_LocalRanges.end())
                {
                    return k_It->second;
                }
            }
            return IntInterval::ForType(expr.m_Type);
        }
        if (expr.m_Kind == Expr::Kind::Index)
        {
            // Legal value range of the loaded element type (e.g., u8 -> [0, 255]).
            return IntInterval::ForType(expr.m_Type);
        }
        if (expr.m_Kind == Expr::Kind::Cast)
        {
            if (expr.m_Args.size() == 1 && expr.m_Args[0] != nullptr)
            {
                const IntInterval k_Inner = Eval(*expr.m_Args[0]);
                return IntervalWiden(k_Inner, expr.m_Args[0]->m_Type, expr.m_Type);
            }
            return IntInterval::Top();
        }
        if (expr.m_Kind == Expr::Kind::Binary)
        {
            if (expr.m_Args.size() == 2 && expr.m_Args[0] != nullptr && expr.m_Args[1] != nullptr &&
                expr.m_Type.Integer())
            {
                const IntInterval k_L = Eval(*expr.m_Args[0]);
                const IntInterval k_R = Eval(*expr.m_Args[1]);
                IntInterval res = IntInterval::Top();
                if (expr.m_Text == "+")
                {
                    res = IntervalAdd(k_L, k_R);
                }
                else if (expr.m_Text == "-")
                {
                    res = IntervalSub(k_L, k_R);
                }
                else if (expr.m_Text == "*")
                {
                    res = IntervalMul(k_L, k_R);
                }
                else
                {
                    return IntInterval::Top();
                }
                if (IntervalFitsInType(res, expr.m_Type))
                {
                    m_ProvenExprs.push_back(&expr);
                    return res;
                }
                return IntInterval::Top();
            }
            return IntInterval::Top();
        }
        return IntInterval::Top();
    }
};

} // namespace

auto IntInterval::ForType(const Type& type) noexcept -> IntInterval
{
    const auto k_Min = TypeMinWide(type);
    const auto k_Max = TypeMaxWide(type);
    if (!k_Min || !k_Max)
    {
        return Top();
    }
    return Range(*k_Min, *k_Max);
}

auto IntervalAdd(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval
{
    if (a.IsBottom() || b.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (a.IsTop() || b.IsTop())
    {
        return IntInterval::Top();
    }
    if (!WithinSafeWide(a.m_Lo) || !WithinSafeWide(a.m_Hi) || !WithinSafeWide(b.m_Lo) || !WithinSafeWide(b.m_Hi))
    {
        return IntInterval::Top();
    }
    return IntInterval::Range(a.m_Lo + b.m_Lo, a.m_Hi + b.m_Hi);
}

auto IntervalSub(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval
{
    if (a.IsBottom() || b.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (a.IsTop() || b.IsTop())
    {
        return IntInterval::Top();
    }
    if (!WithinSafeWide(a.m_Lo) || !WithinSafeWide(a.m_Hi) || !WithinSafeWide(b.m_Lo) || !WithinSafeWide(b.m_Hi))
    {
        return IntInterval::Top();
    }
    return IntInterval::Range(a.m_Lo - b.m_Hi, a.m_Hi - b.m_Lo);
}

auto IntervalMul(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval
{
    if (a.IsBottom() || b.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (a.IsTop() || b.IsTop())
    {
        return IntInterval::Top();
    }
    // Limit product operands so 256-bit Wide cannot wrap.
    const Wide k_MulLim = WidePow2(110U);
    const auto k_Ok = [&](Wide v)
    {
        return v >= -k_MulLim && v <= k_MulLim;
    };
    if (!k_Ok(a.m_Lo) || !k_Ok(a.m_Hi) || !k_Ok(b.m_Lo) || !k_Ok(b.m_Hi))
    {
        return IntInterval::Top();
    }
    const Wide k_P1 = a.m_Lo * b.m_Lo;
    const Wide k_P2 = a.m_Lo * b.m_Hi;
    const Wide k_P3 = a.m_Hi * b.m_Lo;
    const Wide k_P4 = a.m_Hi * b.m_Hi;
    const Wide k_Min = std::min(std::min(k_P1, k_P2), std::min(k_P3, k_P4));
    const Wide k_Max = std::max(std::max(k_P1, k_P2), std::max(k_P3, k_P4));
    return IntInterval::Range(k_Min, k_Max);
}

auto IntervalWiden(const IntInterval& a, const Type& from, const Type& to) noexcept -> IntInterval
{
    if (a.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (!from.Integer() || !to.Integer())
    {
        return IntInterval::Top();
    }
    const IntInterval k_Source = a.IsBounded() ? a : IntInterval::ForType(from);
    if (!k_Source.IsBounded())
    {
        return IntInterval::Top();
    }
    // Value-preserving check: mathematical interval must already lie within target type's legal range.
    if (!IntervalFitsInType(k_Source, to))
    {
        return IntInterval::Top();
    }
    return k_Source;
}

auto IntervalJoin(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval
{
    if (a.IsBottom())
    {
        return b;
    }
    if (b.IsBottom())
    {
        return a;
    }
    if (a.IsTop() || b.IsTop())
    {
        return IntInterval::Top();
    }
    return IntInterval::Range(std::min(a.m_Lo, b.m_Lo), std::max(a.m_Hi, b.m_Hi));
}

auto IntervalIntersect(const IntInterval& a, const IntInterval& b) noexcept -> IntInterval
{
    if (a.IsBottom() || b.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (a.IsTop())
    {
        return b;
    }
    if (b.IsTop())
    {
        return a;
    }
    return IntInterval::Range(std::max(a.m_Lo, b.m_Lo), std::min(a.m_Hi, b.m_Hi));
}

auto IntervalFitsInType(const IntInterval& interval, const Type& targetType) noexcept -> bool
{
    if (!interval.IsBounded())
    {
        return false;
    }
    const auto k_Min = TypeMinWide(targetType);
    const auto k_Max = TypeMaxWide(targetType);
    if (!k_Min || !k_Max)
    {
        return false;
    }
    return interval.m_Lo >= *k_Min && interval.m_Hi <= *k_Max;
}

auto CountedReductionPrefixRange(const IntInterval& init, const IntInterval& term, uint64_t maxCount) noexcept
    -> IntInterval
{
    if (init.IsBottom() || term.IsBottom())
    {
        return IntInterval::Bottom();
    }
    if (!init.IsBounded() || !term.IsBounded())
    {
        return IntInterval::Top();
    }
    const Wide k_N = static_cast<Wide>(maxCount);
    const Wide k_NegStep = term.m_Lo < Wide{0} ? term.m_Lo : Wide{0};
    const Wide k_PosStep = term.m_Hi > Wide{0} ? term.m_Hi : Wide{0};
    if (!WithinSafeWide(init.m_Lo) || !WithinSafeWide(init.m_Hi) || !WithinSafeWide(k_NegStep) ||
        !WithinSafeWide(k_PosStep))
    {
        return IntInterval::Top();
    }
    return IntInterval::Range(init.m_Lo + k_N * k_NegStep, init.m_Hi + k_N * k_PosStep);
}

auto MaxSafeNonNegativeReductionCount(const IntInterval& init, const IntInterval& term, const Type& targetType) noexcept
    -> std::optional<uint64_t>
{
    if (!init.IsBounded() || !term.IsBounded() || !targetType.Integer())
    {
        return std::nullopt;
    }
    // Restrict reduction optimization to nonnegative terms (I06.2).
    if (term.m_Lo < Wide{0})
    {
        return std::nullopt;
    }
    if (!IntervalFitsInType(init, targetType))
    {
        return std::nullopt;
    }
    const auto k_MaxOpt = TypeMaxWide(targetType);
    if (!k_MaxOpt)
    {
        return std::nullopt;
    }
    if (term.m_Hi == Wide{0})
    {
        return std::numeric_limits<uint64_t>::max();
    }
    const Wide k_Headroom = *k_MaxOpt - init.m_Hi;
    if (k_Headroom < Wide{0})
    {
        return std::nullopt;
    }
    const Wide k_MaxTrips = k_Headroom / term.m_Hi;
    if (k_MaxTrips <= Wide{0})
    {
        return uint64_t{0};
    }
    const Wide k_U64Max = static_cast<Wide>(std::numeric_limits<uint64_t>::max());
    if (k_MaxTrips >= k_U64Max)
    {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(k_MaxTrips);
}

auto AnalyzeLoopRangeProof(const Stmt& loopStmt, const Function& fn, const LoopInductionProof& induction)
    -> LoopRangeProof
{
    LoopRangeProof out;
    if (!induction.m_Valid || loopStmt.m_Body == nullptr)
    {
        out.m_RejectReason = "invalid_induction";
        return out;
    }
    if (StmtHasDisallowedBodyConstruct(*loopStmt.m_Body))
    {
        out.m_RejectReason = "disallowed_body_construct";
        return out;
    }

    // Collect top-level statements inside the loop block.
    std::vector<const Stmt*> stmts;
    if (loopStmt.m_Body->m_Kind == Stmt::Kind::Block)
    {
        for (const auto& s : loopStmt.m_Body->m_Statements)
        {
            if (s != nullptr)
            {
                stmts.push_back(s.Get());
            }
        }
    }
    else
    {
        stmts.push_back(loopStmt.m_Body.Get());
    }
    if (stmts.empty() || stmts.size() > LoopRangeProof::k_MaxTrackedValues + 1)
    {
        out.m_RejectReason = "unsupported_body_shape";
        return out;
    }

    // Find the single reduction assignment `acc = acc + term` or `acc += term`,
    // and track immutable loop-body temporary bindings (up to k_MaxTrackedValues).
    const Stmt* reductionStmt = nullptr;
    int accSymbol = -1;
    std::unordered_map<int, IntInterval> localRanges;
    std::vector<const Expr*> bindingProvenExprs;
    size_t totalExprs = 0;

    for (const Stmt* s : stmts)
    {
        if (s->m_Kind == Stmt::Kind::Binding && s->m_Symbol >= 0 && s->m_Expr != nullptr)
        {
            if (localRanges.size() >= LoopRangeProof::k_MaxTrackedValues)
            {
                out.m_RejectReason = "budget_exceeded";
                return out;
            }
            EvalContext evalCtx{localRanges, -1, totalExprs, false, false, {}};
            const IntInterval k_ValRange = evalCtx.Eval(*s->m_Expr);
            totalExprs = evalCtx.m_AnalyzedExprs;
            if (evalCtx.m_BudgetExceeded)
            {
                out.m_RejectReason = "budget_exceeded";
                return out;
            }
            localRanges.emplace(s->m_Symbol, k_ValRange);
            bindingProvenExprs.insert(bindingProvenExprs.end(), evalCtx.m_ProvenExprs.begin(),
                                      evalCtx.m_ProvenExprs.end());
            continue;
        }
        if (s->m_Kind == Stmt::Kind::Assign && s->m_Place != nullptr && s->m_Expr != nullptr)
        {
            if (reductionStmt != nullptr)
            {
                out.m_RejectReason = "multiple_assignments";
                return out;
            }
            if (s->m_Place->m_Kind != Expr::Kind::Name || !s->m_Place->m_LinkName.Empty() || s->m_Place->m_Symbol < 0)
            {
                out.m_RejectReason = "non_local_accumulator";
                return out;
            }
            reductionStmt = s;
            accSymbol = s->m_Place->m_Symbol;
            continue;
        }
        out.m_RejectReason = "unsupported_stmt_in_body";
        return out;
    }

    if (reductionStmt == nullptr || accSymbol < 0 || !reductionStmt->m_Place->m_Type.Integer())
    {
        out.m_RejectReason = "no_integer_reduction";
        return out;
    }
    if (!IsSimpleNonEscapingLocal(fn, accSymbol))
    {
        out.m_RejectReason = "escaping_accumulator";
        return out;
    }

    // Verify `acc = acc + term` or `acc += term` (`Binary("+")` where one side is `acc` / `PlaceValue`).
    const Expr& rhs = *reductionStmt->m_Expr;
    if (rhs.m_Kind != Expr::Kind::Binary || rhs.m_Text != "+" || rhs.m_Args.size() != 2 || rhs.m_Args[0] == nullptr ||
        rhs.m_Args[1] == nullptr)
    {
        out.m_RejectReason = "not_additive_reduction";
        return out;
    }
    const auto k_IsAccRef = [&](const Expr& e) -> bool
    {
        return (e.m_Kind == Expr::Kind::Name && e.m_LinkName.Empty() && e.m_Symbol == accSymbol) ||
               (e.m_Kind == Expr::Kind::PlaceValue && reductionStmt->m_Op == "+=");
    };
    const Expr* termExpr = nullptr;
    if (k_IsAccRef(*rhs.m_Args[0]))
    {
        termExpr = rhs.m_Args[1].Get();
    }
    else if (k_IsAccRef(*rhs.m_Args[1]))
    {
        termExpr = rhs.m_Args[0].Get();
    }
    else
    {
        out.m_RejectReason = "rhs_not_acc_plus_term";
        return out;
    }

    // Find initial value interval of accumulator before loop.
    InitFinder finder{accSymbol, &loopStmt, false, false, std::nullopt};
    if (fn.m_Body != nullptr)
    {
        finder.ScanStmt(*fn.m_Body);
    }
    if (finder.m_Unsafe || !finder.m_Init || !finder.m_Init->IsBounded())
    {
        out.m_RejectReason = "unknown_accumulator_init";
        return out;
    }

    // Evaluate term interval and check all intermediates fit without overflow.
    EvalContext termEval{localRanges, accSymbol, totalExprs, false, false, {}};
    const IntInterval k_TermRange = termEval.Eval(*termExpr);
    out.m_AnalyzedExprCount = termEval.m_AnalyzedExprs;
    if (termEval.m_BudgetExceeded)
    {
        out.m_RejectReason = "budget_exceeded";
        return out;
    }
    if (termEval.m_ReferencesAccumulator)
    {
        out.m_RejectReason = "nonlinear_recurrence";
        return out;
    }
    if (!k_TermRange.IsBounded() || k_TermRange.m_Lo < Wide{0})
    {
        out.m_RejectReason = "term_not_bounded_nonnegative";
        return out;
    }

    const Type& accType = reductionStmt->m_Place->m_Type;
    const auto k_MaxSafe = MaxSafeNonNegativeReductionCount(*finder.m_Init, k_TermRange, accType);
    if (!k_MaxSafe || *k_MaxSafe == 0)
    {
        out.m_RejectReason = "zero_safe_trip_count";
        return out;
    }

    out.m_AccumulatorSymbol = accSymbol;
    out.m_InitInterval = *finder.m_Init;
    out.m_TermInterval = k_TermRange;
    out.m_MaxSafeTripCount = *k_MaxSafe;

    // Collect all proven-safe arithmetic expressions (intermediates + the reduction add itself!).
    for (const Expr* e : bindingProvenExprs)
    {
        out.m_ProvenNoOverflowExprs.insert(e);
    }
    for (const Expr* e : termEval.m_ProvenExprs)
    {
        out.m_ProvenNoOverflowExprs.insert(e);
    }
    out.m_ProvenNoOverflowExprs.insert(&rhs);

    if (induction.m_BoundConstLength && *induction.m_BoundConstLength <= *k_MaxSafe)
    {
        out.m_Valid = true;
        out.m_StaticallyProven = true;
        out.m_NeedsTripCountGuard = false;
        out.m_PrefixInterval = CountedReductionPrefixRange(*finder.m_Init, k_TermRange, *induction.m_BoundConstLength);
        return out;
    }
    if (induction.m_BoundExpr != nullptr)
    {
        out.m_Valid = true;
        out.m_StaticallyProven = false;
        out.m_NeedsTripCountGuard = true;
        out.m_PrefixInterval = CountedReductionPrefixRange(*finder.m_Init, k_TermRange, *k_MaxSafe);
        return out;
    }
    out.m_RejectReason = "no_bound_expr";
    return out;
}

} // namespace Agni::Lowering
