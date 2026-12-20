#include "partition/CrossUnit.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

namespace
{
void CheckCopies()
{
    Agni::Function f{};
    f.m_Body = Agni::MakeStmt();
    f.m_PublicSymbol = true;
    f.m_Span = {5, 197};
    Agni::Partition units;
    units.m_FunctionUnits.emplace(&f, 1);
    units.m_UnitBuckets = {1, 1};
    units.m_UnitOrigins = {Agni::CopyOrigin::Root, Agni::CopyOrigin::Dependency};
    if (Agni::CopiedFrom(units, f))
    {
        throw std::runtime_error("cross-unit disabled");
    }
    units.m_CrossUnitInline = true;
    if (Agni::CopiedFrom(units, f) != 1)
    {
        throw std::runtime_error("dependency at threshold");
    }
    ++f.m_Span.m_End;
    if (Agni::CopiedFrom(units, f) || Agni::CopiedFrom(units, f, true, 0) != 1 || Agni::CopiedFrom(units, f, true, 1))
    {
        throw std::runtime_error("loop bonus outside direct call");
    }
    units.m_UnitOrigins[1] = Agni::CopyOrigin::Standard;
    if (Agni::CopiedFrom(units, f) != 1)
    {
        throw std::runtime_error("standard library threshold");
    }
    f.m_InlineHint = "noinline";
    if (Agni::CopiedFrom(units, f, true, 0))
    {
        throw std::runtime_error("noinline ignored");
    }
    f.m_PublicSymbol = false;
    if (Agni::CopiedFrom(units, f) != 1)
    {
        throw std::runtime_error("must copy private callee for linkage");
    }
    units.m_UnitBuckets[1] = 2;
    if (Agni::CopiedFrom(units, f))
    {
        throw std::runtime_error("bucketed unit exposes its functions");
    }
    f.m_Instance = true;
    if (Agni::CopiedFrom(units, f) != 1)
    {
        throw std::runtime_error("unowned instance needs a copy");
    }
    units.m_InstancesOwned = true;
    if (Agni::CopiedFrom(units, f))
    {
        throw std::runtime_error("owned noinline instance has its own shard");
    }
}

void CheckLoopCalls()
{
    Agni::Function f{};
    f.m_Body = Agni::MakeStmt();
    f.m_Body->m_Kind = Agni::Stmt::Kind::For;
    f.m_Body->m_Init = Agni::MakeStmt();
    f.m_Body->m_Init->m_Kind = Agni::Stmt::Kind::Expression;
    f.m_Body->m_Init->m_Expr = Agni::MakeExpr();
    f.m_Body->m_Init->m_Expr->m_Kind = Agni::Expr::Kind::Call;
    f.m_Body->m_Init->m_Expr->m_LinkName = "once";
    f.m_Body->m_Condition = Agni::MakeExpr();
    f.m_Body->m_Condition->m_Kind = Agni::Expr::Kind::Call;
    f.m_Body->m_Condition->m_LinkName = "repeat";
    Agni::Cgu cgu;
    cgu.m_Fns.push_back({0, &f});
    if (Agni::CollectLoopCalled(cgu) != std::unordered_set<std::string>{"repeat"})
    {
        throw std::runtime_error("for-loop initialization executes once");
    }
    const auto k_Hot = Agni::DecodeCrossUnitCallee("*repeat");
    const auto k_Cold = Agni::DecodeCrossUnitCallee("once");
    if (k_Hot.m_Name != "repeat" || !k_Hot.m_LoopHot || k_Cold.m_Name != "once" || k_Cold.m_LoopHot)
    {
        throw std::runtime_error("cache callee marker");
    }
}
} // namespace

auto main() -> int
try
{
    CheckCopies();
    CheckLoopCalls();
    return 0;
}
catch (const std::exception& e)
{
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
