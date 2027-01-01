#include "partition/CrossUnitCost.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/CrossUnit.hpp"
#include "platform/Environment.hpp"

namespace Agni
{
namespace
{

constexpr uint32_t k_WeightScalarOp = 1;
constexpr uint32_t k_WeightMemOp = 2;
constexpr uint32_t k_WeightBranch = 3;
constexpr uint32_t k_WeightDirectCall = 5;
constexpr uint32_t k_WeightIndirectCall = 8;
constexpr uint32_t k_WeightLoop = 8;

constexpr uint32_t k_StdStructuralCap = 160;
constexpr uint32_t k_DepStructuralCap = 48;
constexpr uint32_t k_RootStructuralCap = 48;
constexpr uint32_t k_ExplicitInlineStructuralCap = 640;

constexpr uint32_t k_TinyScoreThreshold = 12;
constexpr uint32_t k_TinyBenefit = 8;
constexpr uint32_t k_WrapperBenefit = 6;
constexpr uint32_t k_KnownTargetBenefitPerCall = 2;
constexpr uint32_t k_KnownTargetBenefitCap = 8;
constexpr uint32_t k_ConstArgBenefitPerCall = 2;
constexpr uint32_t k_ConstArgBenefitCap = 8;
constexpr uint32_t k_ExpressionBodyBenefit = 4;
constexpr uint32_t k_ClosureBenefit = 4;
constexpr uint32_t k_InlineHintBenefit = 8;

auto IsCopyableForShadow(const Function& fn) -> bool
{
    return fn.m_Body && !fn.m_Builtin && !fn.m_Test && !fn.m_Bench && fn.m_CAbi == Function::CAbi::None &&
           !fn.m_AsyncOp && !fn.m_AsyncBody && !fn.m_AsyncPoll;
}

auto StructuralCap(CopyOrigin origin) noexcept -> uint32_t
{
    switch (origin)
    {
    case CopyOrigin::Standard:
        return k_StdStructuralCap;
    case CopyOrigin::Dependency:
        return k_DepStructuralCap;
    case CopyOrigin::Root:
        return k_RootStructuralCap;
    }

    return k_RootStructuralCap;
}

auto IsConstantLiteralExpr(const Expr& expr) noexcept -> bool
{
    return expr.m_Kind == Expr::Kind::Integer || expr.m_Kind == Expr::Kind::Float ||
           expr.m_Kind == Expr::Kind::Boolean || expr.m_Kind == Expr::Kind::Null;
}

auto HasAllConstantArgs(const Expr& call) noexcept -> bool
{
    if (call.m_Args.empty())
    {
        return false;
    }
    for (const auto& arg : call.m_Args)
    {
        if (!arg || !IsConstantLiteralExpr(*arg))
        {
            return false;
        }
    }
    return true;
}

auto IsDirectCall(const Expr& expr) noexcept -> bool
{
    return !expr.m_LinkName.Empty() && expr.m_DynSlot != Expr::k_FnPointerSlot && expr.m_DynInterface == nullptr;
}

void ClassifyStmt(const Stmt& stmt, StructuralBodyScore& score) noexcept
{
    switch (stmt.m_Kind)
    {
    case Stmt::Kind::While:
    case Stmt::Kind::For:
        ++score.m_Loops;
        break;
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    case Stmt::Kind::Match:
        ++score.m_Branches;
        break;
    case Stmt::Kind::Assign:
        ++score.m_MemOps;
        break;
    case Stmt::Kind::Binding:
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        ++score.m_ScalarOps;
        break;
    case Stmt::Kind::Block:
    case Stmt::Kind::Expression:
    case Stmt::Kind::Defer:
    case Stmt::Kind::Discard:
    case Stmt::Kind::ConstFor:
        break;
    }
}

void ClassifyExpr(const Expr& expr, StructuralBodyScore& score, uint32_t& constArgCallCount) noexcept
{
    switch (expr.m_Kind)
    {
    case Expr::Kind::Call:
    case Expr::Kind::MethodCall:
        if (IsDirectCall(expr))
        {
            ++score.m_DirectCalls;
            if (HasAllConstantArgs(expr))
            {
                ++constArgCallCount;
            }
        }
        else
        {
            ++score.m_IndirectCalls;
        }
        break;
    case Expr::Kind::PointerMethod:
        if (IsDirectCall(expr))
        {
            ++score.m_DirectCalls;
        }
        else
        {
            ++score.m_ScalarOps;
        }
        break;
    case Expr::Kind::Await:
        if (IsDirectCall(expr))
        {
            ++score.m_DirectCalls;
        }
        else
        {
            ++score.m_IndirectCalls;
        }
        break;
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::OptionalTest:
        ++score.m_Branches;
        break;
    case Expr::Kind::Binary:
        if (expr.m_Text == "&&" || expr.m_Text == "||")
        {
            ++score.m_Branches;
        }
        else
        {
            ++score.m_ScalarOps;
        }
        break;
    case Expr::Kind::Initializer:
    case Expr::Kind::Member:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
    case Expr::Kind::New:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
        ++score.m_MemOps;
        break;
    case Expr::Kind::Variant:
        if (!expr.m_Args.empty())
        {
            ++score.m_MemOps;
        }
        break;
    case Expr::Kind::Unary:
    case Expr::Kind::Cast:
    case Expr::Kind::Length:
    case Expr::Kind::Present:
        ++score.m_ScalarOps;
        break;
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Null:
        break;
    }
}

auto ComputeTotalScore(const StructuralBodyScore& score) noexcept -> uint32_t
{
    const uint64_t k_Total = static_cast<uint64_t>(score.m_ScalarOps) * k_WeightScalarOp +
                             static_cast<uint64_t>(score.m_MemOps) * k_WeightMemOp +
                             static_cast<uint64_t>(score.m_Branches) * k_WeightBranch +
                             static_cast<uint64_t>(score.m_DirectCalls) * k_WeightDirectCall +
                             static_cast<uint64_t>(score.m_IndirectCalls) * k_WeightIndirectCall +
                             static_cast<uint64_t>(score.m_Loops) * k_WeightLoop;
    constexpr uint64_t k_MaxScore = std::numeric_limits<uint32_t>::max();
    return static_cast<uint32_t>(std::min(k_Total, k_MaxScore));
}

auto BytePolicyAccepts(const Partition& partition, const Function& fn, CopyOrigin origin, size_t sourceBytes) -> bool
{
    const auto& budget = partition.m_CrossUnitBudget;
    if (fn.m_InlineHint == "always" || (fn.m_InlineHint == "inline" && fn.m_Closure))
    {
        return true;
    }
    if (fn.m_InlineHint == "inline")
    {
        return sourceBytes <= budget.m_ExplicitInlineMaxBytes;
    }
    if (fn.m_InlineHint == "noinline")
    {
        return false;
    }
    if (budget.m_ExplicitInlineOnly)
    {
        return fn.m_Instance && sourceBytes <= budget.m_StdCalleeMaxBytes;
    }
    if (sourceBytes <= budget.CalleeMaxBytes(origin))
    {
        return true;
    }
    return sourceBytes <= budget.m_StdCalleeMaxBytes && (fn.m_Closure || IsClosureSpecialized(partition, fn));
}

auto StructuralPolicyAccepts(const Partition& partition, const Function& fn, CopyOrigin origin,
                             const StructuralBodyScore& score, bool byteAccepts) -> bool
{
    const auto& budget = partition.m_CrossUnitBudget;
    if (fn.m_InlineHint == "always" || (fn.m_InlineHint == "inline" && fn.m_Closure))
    {
        return true;
    }
    if (fn.m_InlineHint == "inline")
    {
        if (score.m_IncompleteBody)
        {
            return score.m_SourceBytes <= budget.m_ExplicitInlineMaxBytes;
        }
        return score.m_TotalScore <= k_ExplicitInlineStructuralCap &&
               score.m_SourceBytes <= budget.m_ExplicitInlineMaxBytes;
    }
    if (fn.m_InlineHint == "noinline")
    {
        return false;
    }
    if (budget.m_ExplicitInlineOnly)
    {
        if (!fn.m_Instance)
        {
            return false;
        }
        if (score.m_IncompleteBody)
        {
            return byteAccepts;
        }
        return byteAccepts && score.m_TotalScore <= k_StdStructuralCap;
    }
    if (score.m_IncompleteBody)
    {
        return byteAccepts;
    }
    uint32_t effectiveCap = StructuralCap(origin);
    if (fn.m_Closure || IsClosureSpecialized(partition, fn))
    {
        effectiveCap = std::max(effectiveCap, k_StdStructuralCap);
    }
    return score.m_TotalScore <= effectiveCap;
}

} // namespace

auto ParseCostModelMode() -> CostModelMode
{
    const auto k_Value = TryEnvironmentValue("AGNI_INTERNAL_COST_MODEL");
    if (k_Value && *k_Value && **k_Value == "shadow")
    {
        return CostModelMode::Shadow;
    }
    return CostModelMode::Off;
}

auto EvaluateStructuralBodyScore(const Function& fn) -> StructuralBodyScore
{
    StructuralBodyScore score;
    score.m_SourceBytes = FunctionSourceBytes(fn);
    if (!fn.m_Body)
    {
        score.m_IncompleteBody = true;
        return score;
    }

    uint32_t constArgCallCount = 0;
    std::vector<const Stmt*> stmts;
    std::vector<const Expr*> exprs;
    stmts.push_back(fn.m_Body.Get());

    while (!stmts.empty())
    {
        const Stmt* stmt = stmts.back();
        stmts.pop_back();
        ClassifyStmt(*stmt, score);

        if (stmt->m_Init)
        {
            stmts.push_back(stmt->m_Init.Get());
        }
        if (stmt->m_Increment)
        {
            stmts.push_back(stmt->m_Increment.Get());
        }
        if (stmt->m_Body)
        {
            stmts.push_back(stmt->m_Body.Get());
        }
        if (stmt->m_Otherwise)
        {
            stmts.push_back(stmt->m_Otherwise.Get());
        }
        for (const auto& child : stmt->m_Statements)
        {
            if (child)
            {
                stmts.push_back(child.Get());
            }
        }
        if (stmt->m_Condition)
        {
            exprs.push_back(stmt->m_Condition.Get());
        }
        if (stmt->m_Place)
        {
            exprs.push_back(stmt->m_Place.Get());
        }
        if (stmt->m_Expr)
        {
            exprs.push_back(stmt->m_Expr.Get());
        }

        while (!exprs.empty())
        {
            const Expr* expr = exprs.back();
            exprs.pop_back();
            ClassifyExpr(*expr, score, constArgCallCount);

            for (const auto& arg : expr->m_Args)
            {
                if (arg)
                {
                    exprs.push_back(arg.Get());
                }
            }
            if (expr->m_UpdateBase)
            {
                exprs.push_back(expr->m_UpdateBase.Get());
            }
            for (const auto& arm : expr->m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                if (arm->m_Guard)
                {
                    exprs.push_back(arm->m_Guard.Get());
                }
                if (arm->m_Expr)
                {
                    exprs.push_back(arm->m_Expr.Get());
                }
                if (arm->m_Body)
                {
                    stmts.push_back(arm->m_Body.Get());
                }
            }
        }
    }

    score.m_TotalScore = ComputeTotalScore(score);

    uint32_t benefit = 0;
    if (score.m_TotalScore <= k_TinyScoreThreshold)
    {
        benefit += k_TinyBenefit;
    }
    if (score.m_Loops == 0 && score.m_Branches == 0 && score.m_DirectCalls == 1 && score.m_IndirectCalls == 0)
    {
        benefit += k_WrapperBenefit;
    }
    if (score.m_DirectCalls > 0 && score.m_IndirectCalls == 0)
    {
        benefit += std::min(score.m_DirectCalls * k_KnownTargetBenefitPerCall, k_KnownTargetBenefitCap);
    }
    if (constArgCallCount > 0)
    {
        benefit += std::min(constArgCallCount * k_ConstArgBenefitPerCall, k_ConstArgBenefitCap);
    }
    if (fn.m_ExpressionBody)
    {
        benefit += k_ExpressionBodyBenefit;
    }
    if (fn.m_Closure)
    {
        benefit += k_ClosureBenefit;
    }
    if (fn.m_InlineHint == "inline" || fn.m_InlineHint == "always")
    {
        benefit += k_InlineHintBenefit;
    }
    score.m_BenefitScore = benefit;

    return score;
}

auto BuildCrossUnitCostShadow(const Partition& partition) -> std::shared_ptr<CrossUnitCostShadow>
{
    const auto k_Start = std::chrono::steady_clock::now();
    auto shadow = std::make_shared<CrossUnitCostShadow>();

    std::vector<std::pair<std::string_view, const Function*>> candidates;
    candidates.reserve(partition.m_Functions.size());
    for (const auto& [k_LinkName, k_Fn] : partition.m_Functions)
    {
        if (k_LinkName.empty() || k_Fn == nullptr || k_Fn->m_InlineHint == "noinline" || !IsCopyableForShadow(*k_Fn))
        {
            continue;
        }
        candidates.emplace_back(k_LinkName, k_Fn);
    }
    std::ranges::sort(candidates,
                      [](const auto& lhs, const auto& rhs)
                      {
                          return lhs.first < rhs.first;
                      });

    shadow->m_Entries.reserve(candidates.size());
    uint64_t totalScoreSum = 0;
    const size_t k_CombinedHardByteCap = partition.m_CrossUnitBudget.m_ExplicitInlineMaxBytes;

    for (const auto& [k_LinkName, k_Fn] : candidates)
    {
        CopyOrigin origin = CopyOrigin::Root;
        if (const auto k_UnitIt = partition.m_FunctionUnits.find(k_Fn); k_UnitIt != partition.m_FunctionUnits.end())
        {
            if (k_UnitIt->second < partition.m_UnitOrigins.size())
            {
                origin = partition.m_UnitOrigins[k_UnitIt->second];
            }
        }

        const StructuralBodyScore k_Score = EvaluateStructuralBodyScore(*k_Fn);
        const bool k_ByteAccepts = BytePolicyAccepts(partition, *k_Fn, origin, k_Score.m_SourceBytes);
        const bool k_StructuralAccepts = StructuralPolicyAccepts(partition, *k_Fn, origin, k_Score, k_ByteAccepts);
        const bool k_CombinedAccepts =
            k_ByteAccepts || (k_StructuralAccepts && k_Score.m_SourceBytes <= k_CombinedHardByteCap);

        ++shadow->m_Summary.m_Evaluated;
        if (k_ByteAccepts == k_StructuralAccepts)
        {
            ++shadow->m_Summary.m_Agreed;
        }
        else if (k_ByteAccepts)
        {
            ++shadow->m_Summary.m_ByteOnlyAccepts;
        }
        else
        {
            ++shadow->m_Summary.m_StructuralOnlyAccepts;
        }
        if (k_CombinedAccepts)
        {
            ++shadow->m_Summary.m_CombinedAccepts;
        }
        totalScoreSum += k_Score.m_TotalScore;

        shadow->m_Entries.push_back(CrossUnitCostEntry{std::string(k_LinkName), origin, k_Score.m_SourceBytes, k_Score,
                                                       k_ByteAccepts, k_StructuralAccepts, k_CombinedAccepts});
    }

    const auto k_End = std::chrono::steady_clock::now();
    shadow->m_Summary.m_Active = true;
    shadow->m_Summary.m_AvgScore =
        shadow->m_Summary.m_Evaluated > 0 ? totalScoreSum / shadow->m_Summary.m_Evaluated : 0;
    shadow->m_Summary.m_ComputeMs = std::chrono::duration<double, std::milli>(k_End - k_Start).count();

    return shadow;
}

} // namespace Agni
