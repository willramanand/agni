#include "lowering/AggregateProof.hpp"

#include "lowering/LoopProof.hpp"

namespace Agni::Lowering
{
namespace
{

[[nodiscard]]
auto ContainsDeferInExpr(const Expr& expr) -> bool;

[[nodiscard]]
auto ContainsDeferInStmt(const Stmt& stmt) -> bool
{
    if (stmt.m_Kind == Stmt::Kind::Defer)
    {
        return true;
    }
    if (stmt.m_Expr != nullptr && ContainsDeferInExpr(*stmt.m_Expr))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ContainsDeferInExpr(*stmt.m_Condition))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ContainsDeferInExpr(*stmt.m_Place))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && ContainsDeferInStmt(*child))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && ContainsDeferInStmt(*stmt.m_Body))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && ContainsDeferInStmt(*stmt.m_Otherwise))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && ContainsDeferInStmt(*stmt.m_Init))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && ContainsDeferInStmt(*stmt.m_Increment))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ContainsDeferInExpr(const Expr& expr) -> bool
{
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ContainsDeferInExpr(*arg))
        {
            return true;
        }
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ContainsDeferInExpr(*arm->m_Guard))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ContainsDeferInExpr(*arm->m_Expr))
        {
            return true;
        }
        if (arm->m_Body != nullptr && ContainsDeferInStmt(*arm->m_Body))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]]
auto CountBindingsInExpr(const Expr& expr, int symbol) -> int;

[[nodiscard]]
auto CountBindingsInStmt(const Stmt& stmt, int symbol) -> int
{
    int count = 0;
    if (stmt.m_Kind == Stmt::Kind::Binding && stmt.m_Symbol == symbol)
    {
        ++count;
    }
    if (stmt.m_Expr != nullptr)
    {
        count += CountBindingsInExpr(*stmt.m_Expr, symbol);
    }
    if (stmt.m_Condition != nullptr)
    {
        count += CountBindingsInExpr(*stmt.m_Condition, symbol);
    }
    if (stmt.m_Place != nullptr)
    {
        count += CountBindingsInExpr(*stmt.m_Place, symbol);
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr)
        {
            count += CountBindingsInStmt(*child, symbol);
        }
    }
    if (stmt.m_Body != nullptr)
    {
        count += CountBindingsInStmt(*stmt.m_Body, symbol);
    }
    if (stmt.m_Otherwise != nullptr)
    {
        count += CountBindingsInStmt(*stmt.m_Otherwise, symbol);
    }
    if (stmt.m_Init != nullptr)
    {
        count += CountBindingsInStmt(*stmt.m_Init, symbol);
    }
    if (stmt.m_Increment != nullptr)
    {
        count += CountBindingsInStmt(*stmt.m_Increment, symbol);
    }
    return count;
}

[[nodiscard]]
auto CountBindingsInExpr(const Expr& expr, int symbol) -> int
{
    int count = 0;
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr)
        {
            count += CountBindingsInExpr(*arg, symbol);
        }
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        for (const int k_Sym : arm->m_Symbols)
        {
            if (k_Sym == symbol)
            {
                ++count;
            }
        }
        if (arm->m_Guard != nullptr)
        {
            count += CountBindingsInExpr(*arm->m_Guard, symbol);
        }
        if (arm->m_Expr != nullptr)
        {
            count += CountBindingsInExpr(*arm->m_Expr, symbol);
        }
        if (arm->m_Body != nullptr)
        {
            count += CountBindingsInStmt(*arm->m_Body, symbol);
        }
    }
    return count;
}

[[nodiscard]]
auto IsReturnedLocalSymbol(const Expr& expr, int symbol) noexcept -> bool
{
    if (expr.m_Kind == Expr::Kind::Name && expr.m_LinkName.Empty() && expr.m_Symbol == symbol)
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Move && expr.m_Args.size() == 1 && expr.m_Args[0] != nullptr)
    {
        const Expr& inner = *expr.m_Args[0];
        return inner.m_Kind == Expr::Kind::Name && inner.m_LinkName.Empty() && inner.m_Symbol == symbol;
    }
    return false;
}

[[nodiscard]]
auto ContainsAnyReturnInExpr(const Expr& expr) -> bool;

[[nodiscard]]
auto ContainsAnyReturnInStmt(const Stmt& stmt) -> bool
{
    if (stmt.m_Kind == Stmt::Kind::Return)
    {
        return true;
    }
    if (stmt.m_Expr != nullptr && ContainsAnyReturnInExpr(*stmt.m_Expr))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ContainsAnyReturnInExpr(*stmt.m_Condition))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ContainsAnyReturnInExpr(*stmt.m_Place))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && ContainsAnyReturnInStmt(*child))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && ContainsAnyReturnInStmt(*stmt.m_Body))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && ContainsAnyReturnInStmt(*stmt.m_Otherwise))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && ContainsAnyReturnInStmt(*stmt.m_Init))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && ContainsAnyReturnInStmt(*stmt.m_Increment))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ContainsAnyReturnInExpr(const Expr& expr) -> bool
{
    if (expr.m_Kind == Expr::Kind::Try)
    {
        return true;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ContainsAnyReturnInExpr(*arg))
        {
            return true;
        }
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ContainsAnyReturnInExpr(*arm->m_Guard))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ContainsAnyReturnInExpr(*arm->m_Expr))
        {
            return true;
        }
        if (arm->m_Body != nullptr && ContainsAnyReturnInStmt(*arm->m_Body))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]]
auto AllReturnsMatchSymbolInExpr(const Expr& expr, int symbol, bool& sawReturn) -> bool;

[[nodiscard]]
auto AllReturnsMatchSymbolInStmt(const Stmt& stmt, int symbol, bool& sawReturn) -> bool
{
    if (stmt.m_Kind == Stmt::Kind::Return)
    {
        sawReturn = true;
        return stmt.m_Expr != nullptr && IsReturnedLocalSymbol(*stmt.m_Expr, symbol);
    }
    if (stmt.m_Expr != nullptr && !AllReturnsMatchSymbolInExpr(*stmt.m_Expr, symbol, sawReturn))
    {
        return false;
    }
    if (stmt.m_Condition != nullptr && !AllReturnsMatchSymbolInExpr(*stmt.m_Condition, symbol, sawReturn))
    {
        return false;
    }
    if (stmt.m_Place != nullptr && !AllReturnsMatchSymbolInExpr(*stmt.m_Place, symbol, sawReturn))
    {
        return false;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && !AllReturnsMatchSymbolInStmt(*child, symbol, sawReturn))
        {
            return false;
        }
    }
    if (stmt.m_Body != nullptr && !AllReturnsMatchSymbolInStmt(*stmt.m_Body, symbol, sawReturn))
    {
        return false;
    }
    if (stmt.m_Otherwise != nullptr && !AllReturnsMatchSymbolInStmt(*stmt.m_Otherwise, symbol, sawReturn))
    {
        return false;
    }
    if (stmt.m_Init != nullptr && !AllReturnsMatchSymbolInStmt(*stmt.m_Init, symbol, sawReturn))
    {
        return false;
    }
    if (stmt.m_Increment != nullptr && !AllReturnsMatchSymbolInStmt(*stmt.m_Increment, symbol, sawReturn))
    {
        return false;
    }
    return true;
}

[[nodiscard]]
auto AllReturnsMatchSymbolInExpr(const Expr& expr, int symbol, bool& sawReturn) -> bool
{
    if (expr.m_Kind == Expr::Kind::Try)
    {
        return false;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && !AllReturnsMatchSymbolInExpr(*arg, symbol, sawReturn))
        {
            return false;
        }
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && !AllReturnsMatchSymbolInExpr(*arm->m_Guard, symbol, sawReturn))
        {
            return false;
        }
        if (arm->m_Expr != nullptr && !AllReturnsMatchSymbolInExpr(*arm->m_Expr, symbol, sawReturn))
        {
            return false;
        }
        if (arm->m_Body != nullptr && !AllReturnsMatchSymbolInStmt(*arm->m_Body, symbol, sawReturn))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto IsParameterSymbol(const Function& fn, int symbol) noexcept -> bool
{
    for (const auto& param : fn.m_Parameters)
    {
        if (param.m_Symbol == symbol)
        {
            return true;
        }
    }
    return false;
}

} // namespace

auto FindNrvoCandidate(const Function& fn, bool resultIndirect) -> NrvoCandidate
{
    if (!resultIndirect || fn.m_Body == nullptr || fn.m_Body->m_Kind != Stmt::Kind::Block || fn.m_AsyncFunction ||
        fn.m_Closure || fn.m_CAbi != Function::CAbi::None || fn.m_Result.NeedsCleanup() ||
        !fn.m_PartialMoves.empty())
    {
        return {};
    }
    if (ContainsDeferInStmt(*fn.m_Body))
    {
        return {};
    }

    const auto& statements = fn.m_Body->m_Statements;
    for (size_t index = 0; index < statements.size(); ++index)
    {
        if (statements[index] == nullptr)
        {
            continue;
        }
        const Stmt& stmt = *statements[index];
        if (stmt.m_Kind != Stmt::Kind::Binding || stmt.m_Symbol < 0 || stmt.m_Expr == nullptr ||
            stmt.m_AsyncLet || stmt.m_DestructurePart || stmt.m_DestructureEnd)
        {
            continue;
        }
        if (!(stmt.m_Type == fn.m_Result))
        {
            continue;
        }
        const int k_Symbol = stmt.m_Symbol;
        if (IsParameterSymbol(fn, k_Symbol))
        {
            continue;
        }
        if (CountBindingsInStmt(*fn.m_Body, k_Symbol) != 1)
        {
            continue;
        }
        if (ExprReferencesSymbol(*stmt.m_Expr, k_Symbol) || ContainsAnyReturnInExpr(*stmt.m_Expr))
        {
            continue;
        }
        if (!IsSimpleNonEscapingLocal(fn, k_Symbol))
        {
            continue;
        }

        bool sawReturn = false;
        bool allMatch = true;
        for (size_t afterIndex = index + 1; afterIndex < statements.size(); ++afterIndex)
        {
            if (statements[afterIndex] != nullptr &&
                !AllReturnsMatchSymbolInStmt(*statements[afterIndex], k_Symbol, sawReturn))
            {
                allMatch = false;
                break;
            }
        }
        if (allMatch && sawReturn)
        {
            return {k_Symbol, "single-return-local"};
        }
    }

    return {};
}

auto CanAssignDirectlyInPlace(const Stmt& assignStmt, const Function& fn) -> bool
{
    if (assignStmt.m_Kind != Stmt::Kind::Assign || assignStmt.m_Op != "=" || assignStmt.m_Type.NeedsCleanup() ||
        assignStmt.m_ValueFirst || assignStmt.m_Place == nullptr || assignStmt.m_Expr == nullptr)
    {
        return false;
    }
    if (assignStmt.m_Place->m_Kind != Expr::Kind::Name || !assignStmt.m_Place->m_LinkName.Empty() ||
        assignStmt.m_Place->m_Symbol < 0)
    {
        return false;
    }
    const int k_TargetSymbol = assignStmt.m_Place->m_Symbol;
    if (!IsSimpleNonEscapingLocal(fn, k_TargetSymbol))
    {
        return false;
    }
    return !ExprReferencesSymbol(*assignStmt.m_Expr, k_TargetSymbol);
}

} // namespace Agni::Lowering
