#include "lowering/LoopProof.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_set>

namespace Agni::Lowering
{
namespace
{

[[nodiscard]]
auto IsLocalNameExpr(const Expr& expr, int symbol) noexcept -> bool
{
    return symbol >= 0 && expr.m_Kind == Expr::Kind::Name && expr.m_LinkName.Empty() && expr.m_Symbol == symbol;
}

[[nodiscard]]
auto IsIntegerConstOne(const Expr& expr) noexcept -> bool
{
    return expr.m_Kind == Expr::Kind::Integer && static_cast<bool>(expr.m_Constant) && *expr.m_Constant == Wide{1};
}

[[nodiscard]]
auto IsFixedArrayType(const Type& type) noexcept -> bool
{
    return type.m_Form == Type::Form::Array && type.m_Length != Type::k_Unsized;
}

[[nodiscard]]
auto IsSliceOrFixedArrayType(const Type& type) noexcept -> bool
{
    if (type.Slice() || IsFixedArrayType(type))
    {
        return true;
    }
    return type.Reference() && type.m_Element != nullptr && IsFixedArrayType(*type.m_Element);
}

[[nodiscard]]
auto FixedArrayLength(const Type& type) noexcept -> std::optional<uint64_t>
{
    if (IsFixedArrayType(type))
    {
        return type.m_Length;
    }
    if (type.Reference() && type.m_Element != nullptr && IsFixedArrayType(*type.m_Element))
    {
        return type.m_Element->m_Length;
    }
    return std::nullopt;
}

[[nodiscard]]
auto UnwrapContainerName(const Expr& base) noexcept -> const Expr*
{
    if (base.m_Kind == Expr::Kind::Name && base.m_LinkName.Empty() && base.m_Symbol >= 0)
    {
        return &base;
    }
    if (base.m_Kind == Expr::Kind::Dereference && base.m_Args.size() == 1 && base.m_Args[0] != nullptr &&
        base.m_Args[0]->m_Kind == Expr::Kind::Name && base.m_Args[0]->m_LinkName.Empty() &&
        base.m_Args[0]->m_Symbol >= 0)
    {
        return base.m_Args[0].Get();
    }
    return nullptr;
}

[[nodiscard]]
auto RootSymbolOfPlace(const Expr& place) noexcept -> int
{
    const Expr* current = &place;
    while (current != nullptr)
    {
        switch (current->m_Kind)
        {
        case Expr::Kind::Name:
            return current->m_LinkName.Empty() ? current->m_Symbol : -1;
        case Expr::Kind::Member:
        case Expr::Kind::Index:
        case Expr::Kind::Dereference:
        case Expr::Kind::Temporary:
            current = current->m_Args.empty() ? nullptr : current->m_Args[0].Get();
            break;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Call:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
        case Expr::Kind::Initializer:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Borrow:
        case Expr::Kind::Move:
        case Expr::Kind::MethodCall:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::New:
        case Expr::Kind::Variant:
        case Expr::Kind::Match:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::Length:
        case Expr::Kind::Subslice:
        case Expr::Kind::RawAddress:
        case Expr::Kind::PointerMethod:
            return -1;
        }
    }
    return -1;
}

[[nodiscard]]
auto IsElementIndexOfContainer(const Expr& expr, int containerSymbol) noexcept -> bool
{
    if (expr.m_Kind != Expr::Kind::Index || expr.m_Args.size() < 2 || expr.m_Args[0] == nullptr)
    {
        return false;
    }
    const Expr* containerName = UnwrapContainerName(*expr.m_Args[0]);
    return containerName != nullptr && containerName->m_Symbol == containerSymbol &&
           IsSliceOrFixedArrayType(containerName->m_Type);
}

[[nodiscard]]
auto StmtReferencesSymbol(const Stmt& stmt, int symbol) -> bool
{
    if (stmt.m_Expr != nullptr && ExprReferencesSymbol(*stmt.m_Expr, symbol))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ExprReferencesSymbol(*stmt.m_Condition, symbol))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ExprReferencesSymbol(*stmt.m_Place, symbol))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && StmtReferencesSymbol(*child, symbol))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && StmtReferencesSymbol(*stmt.m_Body, symbol))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && StmtReferencesSymbol(*stmt.m_Otherwise, symbol))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && StmtReferencesSymbol(*stmt.m_Init, symbol))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && StmtReferencesSymbol(*stmt.m_Increment, symbol))
    {
        return true;
    }
    return false;
}

enum class AccessCheckMode : uint8_t
{
    NonEscaping,
    Immutable,
    ContainerLengthInvariant,
};

[[nodiscard]]
auto ExprViolatesAccessMode(const Expr& expr, int symbol, AccessCheckMode mode) -> bool;

[[nodiscard]]
auto StmtViolatesAccessMode(const Stmt& stmt, int symbol, AccessCheckMode mode) -> bool
{
    switch (stmt.m_Kind)
    {
    case Stmt::Kind::Assign:
        if (stmt.m_Place != nullptr)
        {
            if (mode == AccessCheckMode::Immutable)
            {
                if (RootSymbolOfPlace(*stmt.m_Place) == symbol)
                {
                    return true;
                }
            }
            else if (mode == AccessCheckMode::ContainerLengthInvariant)
            {
                // Element writes `s[i] = ...` cannot change slice/array length; anything else rooted at `s` can.
                if (RootSymbolOfPlace(*stmt.m_Place) == symbol && !IsElementIndexOfContainer(*stmt.m_Place, symbol))
                {
                    return true;
                }
            }
        }
        break;
    case Stmt::Kind::Block:
    case Stmt::Kind::Binding:
    case Stmt::Kind::Expression:
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::Defer:
    case Stmt::Kind::Match:
    case Stmt::Kind::Discard:
    case Stmt::Kind::ConstFor:
        break;
    }

    if (stmt.m_Expr != nullptr && ExprViolatesAccessMode(*stmt.m_Expr, symbol, mode))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ExprViolatesAccessMode(*stmt.m_Condition, symbol, mode))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ExprViolatesAccessMode(*stmt.m_Place, symbol, mode))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && StmtViolatesAccessMode(*child, symbol, mode))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && StmtViolatesAccessMode(*stmt.m_Body, symbol, mode))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && StmtViolatesAccessMode(*stmt.m_Otherwise, symbol, mode))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && StmtViolatesAccessMode(*stmt.m_Init, symbol, mode))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && StmtViolatesAccessMode(*stmt.m_Increment, symbol, mode))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ExprViolatesAccessMode(const Expr& expr, int symbol, AccessCheckMode mode) -> bool
{
    switch (expr.m_Kind)
    {
    case Expr::Kind::Borrow:
        if (!expr.m_Args.empty() && expr.m_Args[0] != nullptr)
        {
            if (mode == AccessCheckMode::NonEscaping)
            {
                if (ExprReferencesSymbol(*expr.m_Args[0], symbol))
                {
                    return true;
                }
            }
            else if (mode == AccessCheckMode::Immutable)
            {
                if (expr.m_Text != "&" && ExprReferencesSymbol(*expr.m_Args[0], symbol))
                {
                    return true;
                }
            }
            else if (mode == AccessCheckMode::ContainerLengthInvariant)
            {
                if (expr.m_Text != "&" && RootSymbolOfPlace(*expr.m_Args[0]) == symbol &&
                    !IsElementIndexOfContainer(*expr.m_Args[0], symbol))
                {
                    return true;
                }
            }
        }
        break;
    case Expr::Kind::RawAddress:
        if (!expr.m_Args.empty() && expr.m_Args[0] != nullptr)
        {
            if (mode == AccessCheckMode::ContainerLengthInvariant)
            {
                if (RootSymbolOfPlace(*expr.m_Args[0]) == symbol || ExprReferencesSymbol(*expr.m_Args[0], symbol))
                {
                    return true;
                }
            }
            else if (ExprReferencesSymbol(*expr.m_Args[0], symbol))
            {
                return true;
            }
        }
        break;
    case Expr::Kind::Move:
        if ((mode == AccessCheckMode::Immutable || mode == AccessCheckMode::ContainerLengthInvariant) &&
            !expr.m_Args.empty() && expr.m_Args[0] != nullptr && ExprReferencesSymbol(*expr.m_Args[0], symbol))
        {
            return true;
        }
        break;
    case Expr::Kind::Subslice:
        if (!expr.m_Args.empty() && expr.m_Args[0] != nullptr)
        {
            if (mode == AccessCheckMode::NonEscaping && ExprReferencesSymbol(*expr.m_Args[0], symbol))
            {
                return true;
            }
            if (mode == AccessCheckMode::Immutable && expr.m_Type.m_Form == Type::Form::MutableReference &&
                ExprReferencesSymbol(*expr.m_Args[0], symbol))
            {
                return true;
            }
        }
        break;
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Dereference:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::PointerMethod:
        break;
    }

    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ExprViolatesAccessMode(*arg, symbol, mode))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase != nullptr && ExprViolatesAccessMode(*expr.m_UpdateBase, symbol, mode))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ExprViolatesAccessMode(*arm->m_Guard, symbol, mode))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ExprViolatesAccessMode(*arm->m_Expr, symbol, mode))
        {
            return true;
        }
        if (arm->m_Body != nullptr && StmtViolatesAccessMode(*arm->m_Body, symbol, mode))
        {
            return true;
        }
    }
    return false;
}

void CollectDeclaredSymbolsInExpr(const Expr& expr, std::unordered_set<int>& outSymbols);

void CollectDeclaredSymbolsInStmt(const Stmt& stmt, std::unordered_set<int>& outSymbols)
{
    if ((stmt.m_Kind == Stmt::Kind::Binding || stmt.m_Kind == Stmt::Kind::IfLet) && stmt.m_Symbol >= 0)
    {
        outSymbols.insert(stmt.m_Symbol);
    }
    if (stmt.m_Expr != nullptr)
    {
        CollectDeclaredSymbolsInExpr(*stmt.m_Expr, outSymbols);
    }
    if (stmt.m_Condition != nullptr)
    {
        CollectDeclaredSymbolsInExpr(*stmt.m_Condition, outSymbols);
    }
    if (stmt.m_Place != nullptr)
    {
        CollectDeclaredSymbolsInExpr(*stmt.m_Place, outSymbols);
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr)
        {
            CollectDeclaredSymbolsInStmt(*child, outSymbols);
        }
    }
    if (stmt.m_Body != nullptr)
    {
        CollectDeclaredSymbolsInStmt(*stmt.m_Body, outSymbols);
    }
    if (stmt.m_Otherwise != nullptr)
    {
        CollectDeclaredSymbolsInStmt(*stmt.m_Otherwise, outSymbols);
    }
    if (stmt.m_Init != nullptr)
    {
        CollectDeclaredSymbolsInStmt(*stmt.m_Init, outSymbols);
    }
    if (stmt.m_Increment != nullptr)
    {
        CollectDeclaredSymbolsInStmt(*stmt.m_Increment, outSymbols);
    }
}

void CollectDeclaredSymbolsInExpr(const Expr& expr, std::unordered_set<int>& outSymbols)
{
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr)
        {
            CollectDeclaredSymbolsInExpr(*arg, outSymbols);
        }
    }
    if (expr.m_UpdateBase != nullptr)
    {
        CollectDeclaredSymbolsInExpr(*expr.m_UpdateBase, outSymbols);
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        for (const int k_Sym : arm->m_Symbols)
        {
            if (k_Sym >= 0)
            {
                outSymbols.insert(k_Sym);
            }
        }
        if (arm->m_Guard != nullptr)
        {
            CollectDeclaredSymbolsInExpr(*arm->m_Guard, outSymbols);
        }
        if (arm->m_Expr != nullptr)
        {
            CollectDeclaredSymbolsInExpr(*arm->m_Expr, outSymbols);
        }
        if (arm->m_Body != nullptr)
        {
            CollectDeclaredSymbolsInStmt(*arm->m_Body, outSymbols);
        }
    }
}

[[nodiscard]]
auto FunctionHasRawAddress(const Function& fn, int symbol) -> bool;

[[nodiscard]]
auto ExprHasRawAddress(const Expr& expr, int symbol) -> bool;

[[nodiscard]]
auto StmtHasRawAddress(const Stmt& stmt, int symbol) -> bool
{
    if (stmt.m_Expr != nullptr && ExprHasRawAddress(*stmt.m_Expr, symbol))
    {
        return true;
    }
    if (stmt.m_Condition != nullptr && ExprHasRawAddress(*stmt.m_Condition, symbol))
    {
        return true;
    }
    if (stmt.m_Place != nullptr && ExprHasRawAddress(*stmt.m_Place, symbol))
    {
        return true;
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr && StmtHasRawAddress(*child, symbol))
        {
            return true;
        }
    }
    if (stmt.m_Body != nullptr && StmtHasRawAddress(*stmt.m_Body, symbol))
    {
        return true;
    }
    if (stmt.m_Otherwise != nullptr && StmtHasRawAddress(*stmt.m_Otherwise, symbol))
    {
        return true;
    }
    if (stmt.m_Init != nullptr && StmtHasRawAddress(*stmt.m_Init, symbol))
    {
        return true;
    }
    if (stmt.m_Increment != nullptr && StmtHasRawAddress(*stmt.m_Increment, symbol))
    {
        return true;
    }
    return false;
}

[[nodiscard]]
auto ExprHasRawAddress(const Expr& expr, int symbol) -> bool
{
    if (expr.m_Kind == Expr::Kind::RawAddress && !expr.m_Args.empty() && expr.m_Args[0] != nullptr &&
        (RootSymbolOfPlace(*expr.m_Args[0]) == symbol || ExprReferencesSymbol(*expr.m_Args[0], symbol)))
    {
        return true;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ExprHasRawAddress(*arg, symbol))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase != nullptr && ExprHasRawAddress(*expr.m_UpdateBase, symbol))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ExprHasRawAddress(*arm->m_Guard, symbol))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ExprHasRawAddress(*arm->m_Expr, symbol))
        {
            return true;
        }
        if (arm->m_Body != nullptr && StmtHasRawAddress(*arm->m_Body, symbol))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]]
auto FunctionHasRawAddress(const Function& fn, int symbol) -> bool
{
    return symbol >= 0 && fn.m_Body != nullptr && StmtHasRawAddress(*fn.m_Body, symbol);
}

[[nodiscard]]
auto FunctionDeclaresSymbol(const Function& fn, int symbol) -> bool
{
    if (symbol < 0)
    {
        return false;
    }
    for (const auto& param : fn.m_Parameters)
    {
        if (param.m_Symbol == symbol)
        {
            return true;
        }
    }
    if (fn.m_Body == nullptr)
    {
        return false;
    }
    std::unordered_set<int> declared;
    CollectDeclaredSymbolsInStmt(*fn.m_Body, declared);
    return declared.contains(symbol);
}

[[nodiscard]]
auto CheckIncrementByOne(const Stmt& inc, int indexSymbol) noexcept -> bool
{
    if (inc.m_Kind != Stmt::Kind::Assign || inc.m_Place == nullptr || inc.m_Expr == nullptr)
    {
        return false;
    }
    if (!IsLocalNameExpr(*inc.m_Place, indexSymbol))
    {
        return false;
    }
    if (inc.m_Op == "+=")
    {
        if (inc.m_Expr->m_Kind == Expr::Kind::Binary && inc.m_Expr->m_Text == "+" && inc.m_Expr->m_Args.size() == 2 &&
            inc.m_Expr->m_Args[0] != nullptr && inc.m_Expr->m_Args[1] != nullptr)
        {
            return inc.m_Expr->m_Args[0]->m_Kind == Expr::Kind::PlaceValue && IsIntegerConstOne(*inc.m_Expr->m_Args[1]);
        }
        return IsIntegerConstOne(*inc.m_Expr);
    }
    if (inc.m_Op == "=")
    {
        if (inc.m_Expr->m_Kind != Expr::Kind::Binary || inc.m_Expr->m_Text != "+" || inc.m_Expr->m_Args.size() != 2 ||
            inc.m_Expr->m_Args[0] == nullptr || inc.m_Expr->m_Args[1] == nullptr)
        {
            return false;
        }
        const bool k_LeftIsIndex =
            IsLocalNameExpr(*inc.m_Expr->m_Args[0], indexSymbol) && IsIntegerConstOne(*inc.m_Expr->m_Args[1]);
        const bool k_RightIsIndex =
            IsIntegerConstOne(*inc.m_Expr->m_Args[0]) && IsLocalNameExpr(*inc.m_Expr->m_Args[1], indexSymbol);
        return k_LeftIsIndex || k_RightIsIndex;
    }
    return false;
}

void CollectIndexedContainersInExpr(const Expr& expr, int indexSymbol, std::vector<const Expr*>& outContainers);

void CollectIndexedContainersInStmt(const Stmt& stmt, int indexSymbol, std::vector<const Expr*>& outContainers)
{
    if (stmt.m_Expr != nullptr)
    {
        CollectIndexedContainersInExpr(*stmt.m_Expr, indexSymbol, outContainers);
    }
    if (stmt.m_Condition != nullptr)
    {
        CollectIndexedContainersInExpr(*stmt.m_Condition, indexSymbol, outContainers);
    }
    if (stmt.m_Place != nullptr)
    {
        CollectIndexedContainersInExpr(*stmt.m_Place, indexSymbol, outContainers);
    }
    for (const auto& child : stmt.m_Statements)
    {
        if (child != nullptr)
        {
            CollectIndexedContainersInStmt(*child, indexSymbol, outContainers);
        }
    }
    if (stmt.m_Body != nullptr)
    {
        CollectIndexedContainersInStmt(*stmt.m_Body, indexSymbol, outContainers);
    }
    if (stmt.m_Otherwise != nullptr)
    {
        CollectIndexedContainersInStmt(*stmt.m_Otherwise, indexSymbol, outContainers);
    }
    if (stmt.m_Init != nullptr)
    {
        CollectIndexedContainersInStmt(*stmt.m_Init, indexSymbol, outContainers);
    }
    if (stmt.m_Increment != nullptr)
    {
        CollectIndexedContainersInStmt(*stmt.m_Increment, indexSymbol, outContainers);
    }
}

void CollectIndexedContainersInExpr(const Expr& expr, int indexSymbol, std::vector<const Expr*>& outContainers)
{
    if (expr.m_Kind == Expr::Kind::Index && expr.m_Args.size() == 2 && expr.m_Args[0] != nullptr &&
        expr.m_Args[1] != nullptr && IsLocalNameExpr(*expr.m_Args[1], indexSymbol))
    {
        if (const Expr* containerName = UnwrapContainerName(*expr.m_Args[0]); containerName != nullptr)
        {
            if (IsSliceOrFixedArrayType(containerName->m_Type))
            {
                outContainers.push_back(containerName);
            }
        }
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr)
        {
            CollectIndexedContainersInExpr(*arg, indexSymbol, outContainers);
        }
    }
    if (expr.m_UpdateBase != nullptr)
    {
        CollectIndexedContainersInExpr(*expr.m_UpdateBase, indexSymbol, outContainers);
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr)
        {
            CollectIndexedContainersInExpr(*arm->m_Guard, indexSymbol, outContainers);
        }
        if (arm->m_Expr != nullptr)
        {
            CollectIndexedContainersInExpr(*arm->m_Expr, indexSymbol, outContainers);
        }
        if (arm->m_Body != nullptr)
        {
            CollectIndexedContainersInStmt(*arm->m_Body, indexSymbol, outContainers);
        }
    }
}

void AppendUnique(std::vector<int>& out, int symbol)
{
    if (std::find(out.begin(), out.end(), symbol) == out.end())
    {
        out.push_back(symbol);
    }
}

} // namespace

auto ExprReferencesSymbol(const Expr& expr, int symbol) -> bool
{
    if (symbol < 0)
    {
        return false;
    }
    if (IsLocalNameExpr(expr, symbol))
    {
        return true;
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg != nullptr && ExprReferencesSymbol(*arg, symbol))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase != nullptr && ExprReferencesSymbol(*expr.m_UpdateBase, symbol))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (arm == nullptr)
        {
            continue;
        }
        if (arm->m_Guard != nullptr && ExprReferencesSymbol(*arm->m_Guard, symbol))
        {
            return true;
        }
        if (arm->m_Expr != nullptr && ExprReferencesSymbol(*arm->m_Expr, symbol))
        {
            return true;
        }
        if (arm->m_Body != nullptr && StmtReferencesSymbol(*arm->m_Body, symbol))
        {
            return true;
        }
    }
    return false;
}

auto IsSimpleNonEscapingLocal(const Function& fn, int symbol) -> bool
{
    if (symbol < 0 || fn.m_Body == nullptr)
    {
        return false;
    }
    return !StmtViolatesAccessMode(*fn.m_Body, symbol, AccessCheckMode::NonEscaping);
}

auto IsImmutableLocalInFunction(const Function& fn, int symbol) -> bool
{
    if (symbol < 0 || fn.m_Body == nullptr || !FunctionDeclaresSymbol(fn, symbol))
    {
        return false;
    }
    return !StmtViolatesAccessMode(*fn.m_Body, symbol, AccessCheckMode::Immutable);
}

auto AnalyzeForWhileLoop(const Stmt& loopStmt, const Function& fn) -> LoopInductionProof
{
    LoopInductionProof proof;

    if (loopStmt.m_Kind != Stmt::Kind::For)
    {
        proof.m_RejectReason = "not-for-loop";
        return proof;
    }
    if (loopStmt.m_Init == nullptr || loopStmt.m_Init->m_Kind != Stmt::Kind::Binding || loopStmt.m_Init->m_Symbol < 0 ||
        loopStmt.m_Init->m_Expr == nullptr)
    {
        proof.m_RejectReason = "missing-index-binding";
        return proof;
    }
    if (loopStmt.m_Condition == nullptr || loopStmt.m_Increment == nullptr || loopStmt.m_Body == nullptr)
    {
        proof.m_RejectReason = "missing-loop-clause";
        return proof;
    }

    const Stmt& init = *loopStmt.m_Init;
    const Type& indexType = init.m_Type;
    if (indexType.m_Form != Type::Form::Named || !indexType.Integer())
    {
        proof.m_RejectReason = "non-integer-index";
        return proof;
    }
    if (init.m_Expr->m_Kind != Expr::Kind::Integer || !static_cast<bool>(init.m_Expr->m_Constant))
    {
        proof.m_RejectReason = "non-constant-init";
        return proof;
    }

    const int k_IndexSymbol = init.m_Symbol;
    const Expr& cond = *loopStmt.m_Condition;
    if (cond.m_Kind != Expr::Kind::Binary || cond.m_Text != "<" || cond.m_Args.size() != 2 ||
        cond.m_Args[0] == nullptr || cond.m_Args[1] == nullptr)
    {
        proof.m_RejectReason = "condition-not-strict-lt";
        return proof;
    }
    if (!IsLocalNameExpr(*cond.m_Args[0], k_IndexSymbol) || !(cond.m_Args[0]->m_Type == indexType) ||
        !(cond.m_Args[1]->m_Type == indexType))
    {
        proof.m_RejectReason = "condition-mismatch";
        return proof;
    }
    if (ExprReferencesSymbol(*cond.m_Args[1], k_IndexSymbol))
    {
        proof.m_RejectReason = "bound-references-index";
        return proof;
    }
    if (!CheckIncrementByOne(*loopStmt.m_Increment, k_IndexSymbol))
    {
        proof.m_RejectReason = "increment-not-plus-one";
        return proof;
    }
    if (StmtViolatesAccessMode(*loopStmt.m_Body, k_IndexSymbol, AccessCheckMode::Immutable) ||
        FunctionHasRawAddress(fn, k_IndexSymbol))
    {
        proof.m_RejectReason = "index-mutated-in-body";
        return proof;
    }

    proof.m_Valid = true;
    proof.m_IndexSymbol = k_IndexSymbol;
    proof.m_IndexType = indexType;
    proof.m_IsUnsigned = !indexType.SignedInt();
    proof.m_StartsNonNegative = proof.m_IsUnsigned || (*init.m_Expr->m_Constant >= Wide{0});
    proof.m_BoundExpr = cond.m_Args[1].Get();
    proof.m_IncrementNoOverflow = true;

    if (!proof.m_StartsNonNegative || indexType.m_Name != "usize")
    {
        return proof;
    }

    std::unordered_set<int> bodyDeclared;
    CollectDeclaredSymbolsInStmt(*loopStmt.m_Body, bodyDeclared);

    const Expr& bound = *proof.m_BoundExpr;
    bool boundIsPureInvariant = false;
    std::optional<uint64_t> boundMaxLen;

    if (bound.m_Kind == Expr::Kind::Length && bound.m_Args.size() == 1 && bound.m_Args[0] != nullptr)
    {
        const Expr* boundContainer = UnwrapContainerName(*bound.m_Args[0]);
        if (boundContainer != nullptr && IsSliceOrFixedArrayType(boundContainer->m_Type) &&
            !bodyDeclared.contains(boundContainer->m_Symbol) && FunctionDeclaresSymbol(fn, boundContainer->m_Symbol) &&
            !StmtViolatesAccessMode(*loopStmt.m_Body, boundContainer->m_Symbol,
                                    AccessCheckMode::ContainerLengthInvariant) &&
            (FixedArrayLength(boundContainer->m_Type).has_value() ||
             !FunctionHasRawAddress(fn, boundContainer->m_Symbol)))
        {
            proof.m_BoundSliceSymbol = boundContainer->m_Symbol;
            boundMaxLen = FixedArrayLength(boundContainer->m_Type);
            boundIsPureInvariant = true;
        }
    }
    else if (bound.m_Kind == Expr::Kind::Integer && static_cast<bool>(bound.m_Constant) &&
             *bound.m_Constant >= Wide{0} && *bound.m_Constant <= static_cast<Wide>(UINT64_MAX))
    {
        const auto k_ConstLen = static_cast<uint64_t>(*bound.m_Constant);
        proof.m_BoundConstLength = k_ConstLen;
        boundMaxLen = k_ConstLen;
        boundIsPureInvariant = true;
    }
    else if (bound.m_Kind == Expr::Kind::Name && bound.m_LinkName.Empty() && bound.m_Symbol >= 0 &&
             bound.m_Type.m_Form == Type::Form::Named && bound.m_Type.m_Name == "usize" &&
             !bodyDeclared.contains(bound.m_Symbol) && FunctionDeclaresSymbol(fn, bound.m_Symbol) &&
             !StmtViolatesAccessMode(*loopStmt.m_Body, bound.m_Symbol, AccessCheckMode::Immutable) &&
             !FunctionHasRawAddress(fn, bound.m_Symbol))
    {
        boundIsPureInvariant = true;
    }

    if (!boundIsPureInvariant)
    {
        return proof;
    }

    std::unordered_set<int> fnDeclared;
    for (const auto& param : fn.m_Parameters)
    {
        if (param.m_Symbol >= 0)
        {
            fnDeclared.insert(param.m_Symbol);
        }
    }
    if (fn.m_Body != nullptr)
    {
        CollectDeclaredSymbolsInStmt(*fn.m_Body, fnDeclared);
    }

    std::vector<const Expr*> indexedContainers;
    CollectIndexedContainersInStmt(*loopStmt.m_Body, k_IndexSymbol, indexedContainers);

    for (const Expr* container : indexedContainers)
    {
        const int k_Sym = container->m_Symbol;
        if (bodyDeclared.contains(k_Sym) || !fnDeclared.contains(k_Sym))
        {
            continue;
        }
        if (StmtViolatesAccessMode(*loopStmt.m_Body, k_Sym, AccessCheckMode::ContainerLengthInvariant))
        {
            continue;
        }

        const auto k_FixedLen = FixedArrayLength(container->m_Type);
        if (!k_FixedLen.has_value() && FunctionHasRawAddress(fn, k_Sym))
        {
            continue;
        }
        const bool k_IsPrimary =
            k_Sym == proof.m_BoundSliceSymbol || (k_FixedLen.has_value() && proof.m_BoundConstLength.has_value() &&
                                                  *proof.m_BoundConstLength <= *k_FixedLen);
        if (k_IsPrimary)
        {
            AppendUnique(proof.m_PrimarySafeContainers, k_Sym);
        }
        else if (std::find(proof.m_PrimarySafeContainers.begin(), proof.m_PrimarySafeContainers.end(), k_Sym) ==
                 proof.m_PrimarySafeContainers.end())
        {
            if (k_FixedLen.has_value() && boundMaxLen.has_value() && *boundMaxLen <= *k_FixedLen)
            {
                AppendUnique(proof.m_PrimarySafeContainers, k_Sym);
            }
            else
            {
                AppendUnique(proof.m_GuardedSecondarySlices, k_Sym);
            }
        }
    }

    return proof;
}

} // namespace Agni::Lowering
