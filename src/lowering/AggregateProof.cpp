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
    if (expr.m_UpdateBase != nullptr && ContainsAnyReturnInExpr(*expr.m_UpdateBase))
    {
        return true;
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

[[nodiscard]]
auto ContainsEarlyExitInExpr(const Expr& expr) -> bool;

[[nodiscard]]
auto ContainsEarlyExitInStmt(const Stmt& stmt) -> bool
{
    if (stmt.m_Kind == Stmt::Kind::Return || stmt.m_Kind == Stmt::Kind::Break || stmt.m_Kind == Stmt::Kind::Continue)
    {
        return true;
    }
    if (stmt.m_Expr != nullptr && ContainsEarlyExitInExpr(*stmt.m_Expr))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ContainsEarlyExitInExpr(*stmt.m_Condition))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ContainsEarlyExitInExpr(*stmt.m_Place))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && ContainsEarlyExitInStmt(*child))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && ContainsEarlyExitInStmt(*stmt.m_Body))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && ContainsEarlyExitInStmt(*stmt.m_Otherwise))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && ContainsEarlyExitInStmt(*stmt.m_Init))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && ContainsEarlyExitInStmt(*stmt.m_Increment))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ContainsEarlyExitInExpr(const Expr& expr) -> bool
{
    if (expr.m_Kind == Expr::Kind::Try)
    {
        return true;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ContainsEarlyExitInExpr(*arg))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase != nullptr && ContainsEarlyExitInExpr(*expr.m_UpdateBase))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ContainsEarlyExitInExpr(*arm->m_Guard))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ContainsEarlyExitInExpr(*arm->m_Expr))
        {
            return true;
        }
        if (arm->m_Body != nullptr && ContainsEarlyExitInStmt(*arm->m_Body))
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
        fn.m_Closure || fn.m_CAbi != Function::CAbi::None || fn.m_Result.NeedsCleanup() || !fn.m_PartialMoves.empty())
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
        if (stmt.m_Kind != Stmt::Kind::Binding || stmt.m_Symbol < 0 || stmt.m_Expr == nullptr || stmt.m_AsyncLet ||
            stmt.m_DestructurePart || stmt.m_DestructureEnd)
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
    if (ContainsEarlyExitInExpr(*assignStmt.m_Expr))
    {
        return false;
    }
    return !ExprReferencesSymbol(*assignStmt.m_Expr, k_TargetSymbol);
}

namespace
{
[[nodiscard]]
auto IsDirectSymbolName(const Expr& expr, int symbol) noexcept -> bool
{
    return expr.m_Kind == Expr::Kind::Name && expr.m_LinkName.Empty() && expr.m_Symbol == symbol;
}

[[nodiscard]]
auto IsDirectPlaceOf(const Expr& expr, int symbol) noexcept -> bool
{
    const Expr* cur = &expr;
    while (cur != nullptr)
    {
        if (IsDirectSymbolName(*cur, symbol))
        {
            return true;
        }
        if (cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index ||
            cur->m_Kind == Expr::Kind::Dereference)
        {
            cur = cur->m_Args.empty() ? nullptr : cur->m_Args[0].Get();
            continue;
        }
        return false;
    }
    return false;
}

[[nodiscard]]
auto ExprEscapesRefParam(const Expr& expr, int symbol) -> bool;

[[nodiscard]]
auto StmtEscapesRefParam(const Stmt& stmt, int symbol) -> bool
{
    if (stmt.m_Place != nullptr)
    {
        if (IsDirectPlaceOf(*stmt.m_Place, symbol))
        {
            if (IsDirectSymbolName(*stmt.m_Place, symbol))
            {
                return true;
            }
            for (size_t i = 1; i < stmt.m_Place->m_Args.size(); ++i)
            {
                if (stmt.m_Place->m_Args[i] != nullptr && ExprEscapesRefParam(*stmt.m_Place->m_Args[i], symbol))
                {
                    return true;
                }
            }
        }
        else if (ExprEscapesRefParam(*stmt.m_Place, symbol))
        {
            return true;
        }
    }
    if (stmt.m_Expr != nullptr && ExprEscapesRefParam(*stmt.m_Expr, symbol))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ExprEscapesRefParam(*stmt.m_Condition, symbol))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && StmtEscapesRefParam(*child, symbol))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && StmtEscapesRefParam(*stmt.m_Body, symbol))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && StmtEscapesRefParam(*stmt.m_Otherwise, symbol))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && StmtEscapesRefParam(*stmt.m_Init, symbol))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && StmtEscapesRefParam(*stmt.m_Increment, symbol))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ExprEscapesRefParam(const Expr& expr, int symbol) -> bool
{
    if (IsDirectSymbolName(expr, symbol))
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Length)
    {
        if (expr.m_Args.size() == 1 && expr.m_Args[0] != nullptr && IsDirectPlaceOf(*expr.m_Args[0], symbol))
        {
            return false;
        }
    }
    else if (expr.m_Kind == Expr::Kind::Index || expr.m_Kind == Expr::Kind::Member ||
             expr.m_Kind == Expr::Kind::Dereference)
    {
        if (!expr.m_Args.empty() && expr.m_Args[0] != nullptr && IsDirectPlaceOf(*expr.m_Args[0], symbol))
        {
            for (size_t i = 1; i < expr.m_Args.size(); ++i)
            {
                if (expr.m_Args[i] != nullptr && ExprEscapesRefParam(*expr.m_Args[i], symbol))
                {
                    return true;
                }
            }
            return false;
        }
    }
    else if (expr.m_Kind == Expr::Kind::Borrow || expr.m_Kind == Expr::Kind::RawAddress ||
             expr.m_Kind == Expr::Kind::Subslice)
    {
        return ExprReferencesSymbol(expr, symbol);
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ExprEscapesRefParam(*arg, symbol))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase != nullptr && ExprEscapesRefParam(*expr.m_UpdateBase, symbol))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ExprEscapesRefParam(*arm->m_Guard, symbol))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ExprEscapesRefParam(*arm->m_Expr, symbol))
        {
            return true;
        }
        if (arm->m_Body != nullptr && StmtEscapesRefParam(*arm->m_Body, symbol))
        {
            return true;
        }
    }
    return false;
}

} // namespace

auto IsNonEscapingRefParam(const Function& fn, int symbol) -> bool
{
    if (symbol < 0 || fn.m_Body == nullptr || fn.m_AsyncFunction || fn.m_Closure || fn.m_CAbi != Function::CAbi::None)
    {
        return false;
    }
    if (fn.m_Result.m_Form != Type::Form::Named || (fn.m_Result.m_Name != "void" && fn.m_Result.Bits() == 0))
    {
        return false;
    }
    return !StmtEscapesRefParam(*fn.m_Body, symbol);
}

} // namespace Agni::Lowering
