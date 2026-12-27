#include "model/Arena.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "base/DepthLimits.hpp"
#include "model/Ast.hpp"
#include "model/Clone.hpp"

namespace Agni
{

static_assert(sizeof(AstPtr<Expr>) == sizeof(void*), "AstPtr<Expr> must be 8 bytes");
static_assert(sizeof(AstPtr<Stmt>) == sizeof(void*), "AstPtr<Stmt> must be 8 bytes");
static_assert(sizeof(AstPtr<MatchArm>) == sizeof(void*), "AstPtr<MatchArm> must be 8 bytes");
static_assert(alignof(Expr) >= 8, "Expr alignment must leave AstPtr tag bit 0 clear");
static_assert(alignof(Stmt) >= 8, "Stmt alignment must leave AstPtr tag bit 0 clear");
static_assert(alignof(MatchArm) >= 8, "MatchArm alignment must leave AstPtr tag bit 0 clear");
#if defined(_MSVC_STL_VERSION) && defined(_WIN64) && _ITERATOR_DEBUG_LEVEL == 2
// Expr::m_NodeId (+8B, 16B-aligned struct -> 672) is intentionally NOT copied in
// CloneExprHeap so every cloned Expr receives a fresh unique identity.
static_assert(sizeof(Expr) == 672, "Expr changed: copy new fields in clone_expr_heap and update sizeof pins");
static_assert(sizeof(Stmt) == 312, "Stmt changed: copy new fields in clone_stmt_heap and update sizeof pins");
static_assert(sizeof(MatchArm) == 496, "MatchArm changed: copy new fields in clone_arm_heap and update "
                                       "sizeof pins");
#endif

AstArena::AstArena() = default;

AstArena::~AstArena()
{
    m_Arms.DestroyAll();
    m_Stmts.DestroyAll();
    m_Exprs.DestroyAll();
}

auto AstArena::AllocatedBytes() const noexcept -> size_t
{
    return m_Exprs.AllocatedBytes() + m_Stmts.AllocatedBytes() + m_Arms.AllocatedBytes();
}

namespace
{

auto MaxCloneDepth() -> size_t
{
    const DepthLimits k_Limits = GetDepthLimits();
    return std::max<size_t>(256, std::max(k_Limits.m_Expression, k_Limits.m_Nesting) * 4);
}

void CheckDepth(size_t depth, size_t maxDepth) noexcept
{
    if (depth > maxDepth)
    {
        std::fputs("internal error: AST recursion depth limit exceeded in to_shared_expr\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
}

auto PatternHasArenaNodes(const MatchPattern* p, size_t depth, size_t maxDepth) -> bool;

auto StmtHasArenaNodes(const Stmt* s, size_t depth, size_t maxDepth) -> bool;

auto ExprHasArenaNodes(const Expr* e, size_t depth, size_t maxDepth) -> bool
{
    if (!e)
    {
        return false;
    }
    CheckDepth(depth, maxDepth);
    for (const auto& arg : e->m_Args)
    {
        if (arg.IsArena() || ExprHasArenaNodes(arg.Get(), depth + 1, maxDepth))
        {
            return true;
        }
    }
    if (e->m_UpdateBase.IsArena() || ExprHasArenaNodes(e->m_UpdateBase.Get(), depth + 1, maxDepth))
    {
        return true;
    }
    for (const auto& arm : e->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm.IsArena())
        {
            return true;
        }
        for (const auto& vp : arm->m_Values)
        {
            if (vp.m_Low.IsArena() || ExprHasArenaNodes(vp.m_Low.Get(), depth + 1, maxDepth) || vp.m_High.IsArena() ||
                ExprHasArenaNodes(vp.m_High.Get(), depth + 1, maxDepth))
            {
                return true;
            }
        }
        if (PatternHasArenaNodes(arm->m_Pattern.get(), depth + 1, maxDepth))
        {
            return true;
        }
        for (const auto& pp : arm->m_PayloadPatterns)
        {
            if (PatternHasArenaNodes(pp.get(), depth + 1, maxDepth))
            {
                return true;
            }
        }
        for (const auto& alt : arm->m_Alternatives)
        {
            for (const auto& pp : alt.m_PayloadPatterns)
            {
                if (PatternHasArenaNodes(pp.get(), depth + 1, maxDepth))
                {
                    return true;
                }
            }
        }
        if (arm->m_Guard.IsArena() || ExprHasArenaNodes(arm->m_Guard.Get(), depth + 1, maxDepth) ||
            arm->m_Expr.IsArena() || ExprHasArenaNodes(arm->m_Expr.Get(), depth + 1, maxDepth) ||
            arm->m_Body.IsArena() || StmtHasArenaNodes(arm->m_Body.Get(), depth + 1, maxDepth))
        {
            return true;
        }
    }
    return false;
}

auto PatternHasArenaNodes(const MatchPattern* p, size_t depth, size_t maxDepth) -> bool
{
    if (!p)
    {
        return false;
    }
    CheckDepth(depth, maxDepth);
    for (const auto& entry : p->m_Entries)
    {
        if (PatternHasArenaNodes(entry.m_Sub.get(), depth + 1, maxDepth))
        {
            return true;
        }
    }
    for (const auto& vp : p->m_Values)
    {
        if (vp.m_Low.IsArena() || ExprHasArenaNodes(vp.m_Low.Get(), depth + 1, maxDepth) || vp.m_High.IsArena() ||
            ExprHasArenaNodes(vp.m_High.Get(), depth + 1, maxDepth))
        {
            return true;
        }
    }
    return false;
}

auto StmtHasArenaNodes(const Stmt* s, size_t depth, size_t maxDepth) -> bool
{
    if (!s)
    {
        return false;
    }
    CheckDepth(depth, maxDepth);
    if (s->m_Expr.IsArena() || ExprHasArenaNodes(s->m_Expr.Get(), depth + 1, maxDepth) || s->m_Condition.IsArena() ||
        ExprHasArenaNodes(s->m_Condition.Get(), depth + 1, maxDepth) || s->m_Place.IsArena() ||
        ExprHasArenaNodes(s->m_Place.Get(), depth + 1, maxDepth))
    {
        return true;
    }
    for (const auto& sub : s->m_Statements)
    {
        if (sub.IsArena() || StmtHasArenaNodes(sub.Get(), depth + 1, maxDepth))
        {
            return true;
        }
    }
    return s->m_Body.IsArena() || StmtHasArenaNodes(s->m_Body.Get(), depth + 1, maxDepth) || s->m_Otherwise.IsArena() ||
           StmtHasArenaNodes(s->m_Otherwise.Get(), depth + 1, maxDepth) || s->m_Init.IsArena() ||
           StmtHasArenaNodes(s->m_Init.Get(), depth + 1, maxDepth) || s->m_Increment.IsArena() ||
           StmtHasArenaNodes(s->m_Increment.Get(), depth + 1, maxDepth);
}

auto CloneExprHeap(const Expr& src, size_t depth, size_t maxDepth) -> E;
auto CloneStmtHeap(const Stmt& src, size_t depth, size_t maxDepth) -> S;

auto ClonePatternHeap(const MatchPattern* src, size_t depth, size_t maxDepth) -> std::shared_ptr<MatchPattern>
{
    if (!src)
    {
        return nullptr;
    }
    CheckDepth(depth, maxDepth);
    auto out = std::make_shared<MatchPattern>();
    out->m_Kind = src->m_Kind;
    out->m_Span = src->m_Span;
    out->m_Name = src->m_Name;
    out->m_StructType = src->m_StructType;
    out->m_Entries.reserve(src->m_Entries.size());
    for (const auto& entry : src->m_Entries)
    {
        out->m_Entries.push_back(
            MatchPattern::Entry{entry.m_Key, entry.m_Span, ClonePatternHeap(entry.m_Sub.get(), depth + 1, maxDepth)});
    }
    out->m_Values.reserve(src->m_Values.size());
    for (const auto& vp : src->m_Values)
    {
        MatchValuePattern copy;
        copy.m_Low = vp.m_Low ? CloneExprHeap(*vp.m_Low, depth + 1, maxDepth) : nullptr;
        copy.m_High = vp.m_High ? CloneExprHeap(*vp.m_High, depth + 1, maxDepth) : nullptr;
        copy.m_Span = vp.m_Span;
        copy.m_Exclusive = vp.m_Exclusive;
        out->m_Values.push_back(std::move(copy));
    }
    out->m_BoolVal = src->m_BoolVal;
    out->m_Arity = src->m_Arity;
    out->m_Rest = src->m_Rest;
    return out;
}

auto CloneArmHeap(const MatchArm& src, size_t depth, size_t maxDepth) -> AstPtr<MatchArm>
{
    CheckDepth(depth, maxDepth);
    auto out = AstPtr<MatchArm>::FromHeap(std::make_unique<MatchArm>());
    out->m_Span = src.m_Span;
    out->m_Variant = src.m_Variant;
    out->m_Fields = src.m_Fields;
    out->m_Bindings = src.m_Bindings;
    out->m_FieldIndices = src.m_FieldIndices;
    out->m_Symbols = src.m_Symbols;
    out->m_Types = src.m_Types;
    out->m_VariantIndex = src.m_VariantIndex;
    out->m_Wildcard = src.m_Wildcard;
    out->m_Terminates = src.m_Terminates;
    out->m_Positional = src.m_Positional;
    out->m_IsStructPattern = src.m_IsStructPattern;
    out->m_OrGroup = src.m_OrGroup;
    out->m_Alternatives.reserve(src.m_Alternatives.size());
    for (const auto& alt : src.m_Alternatives)
    {
        MatchArm::PatternAlternative copy;
        copy.m_Span = alt.m_Span;
        copy.m_Variant = alt.m_Variant;
        copy.m_Fields = alt.m_Fields;
        copy.m_Bindings = alt.m_Bindings;
        copy.m_Positional = alt.m_Positional;
        copy.m_PayloadPatterns.reserve(alt.m_PayloadPatterns.size());
        for (const auto& pp : alt.m_PayloadPatterns)
        {
            copy.m_PayloadPatterns.push_back(ClonePatternHeap(pp.get(), depth + 1, maxDepth));
        }
        out->m_Alternatives.push_back(std::move(copy));
    }
    out->m_Values.reserve(src.m_Values.size());
    for (const auto& vp : src.m_Values)
    {
        MatchValuePattern copy;
        copy.m_Low = vp.m_Low ? CloneExprHeap(*vp.m_Low, depth + 1, maxDepth) : nullptr;
        copy.m_High = vp.m_High ? CloneExprHeap(*vp.m_High, depth + 1, maxDepth) : nullptr;
        copy.m_Span = vp.m_Span;
        copy.m_Exclusive = vp.m_Exclusive;
        out->m_Values.push_back(std::move(copy));
    }
    out->m_Pattern = ClonePatternHeap(src.m_Pattern.get(), depth + 1, maxDepth);
    out->m_PayloadPatterns.reserve(src.m_PayloadPatterns.size());
    for (const auto& pp : src.m_PayloadPatterns)
    {
        out->m_PayloadPatterns.push_back(ClonePatternHeap(pp.get(), depth + 1, maxDepth));
    }
    out->m_FieldPaths = src.m_FieldPaths;
    out->m_FieldTests = src.m_FieldTests;
    out->m_DropPaths = src.m_DropPaths;
    out->m_TargetConditions = src.m_TargetConditions;
    out->m_Guard = src.m_Guard ? CloneExprHeap(*src.m_Guard, depth + 1, maxDepth) : nullptr;
    out->m_Expr = src.m_Expr ? CloneExprHeap(*src.m_Expr, depth + 1, maxDepth) : nullptr;
    out->m_Body = src.m_Body ? CloneStmtHeap(*src.m_Body, depth + 1, maxDepth) : nullptr;
    return out;
}

auto CloneExprHeap(const Expr& src, size_t depth, size_t maxDepth) -> E
{
    CheckDepth(depth, maxDepth);
    auto out = AstPtr<Expr>::FromHeap(std::make_unique<Expr>());
    out->m_Kind = src.m_Kind;
    out->m_Span = src.m_Span;
    out->m_Text = src.m_Text;
    out->m_Args.reserve(src.m_Args.size());
    for (const auto& arg : src.m_Args)
    {
        out->m_Args.push_back(arg ? CloneExprHeap(*arg, depth + 1, maxDepth) : nullptr);
    }
    out->m_Arms.reserve(src.m_Arms.size());
    for (const auto& arm : src.m_Arms)
    {
        out->m_Arms.push_back(arm ? CloneArmHeap(*arm, depth + 1, maxDepth) : nullptr);
    }
    out->m_UpdateBase = src.m_UpdateBase ? CloneExprHeap(*src.m_UpdateBase, depth + 1, maxDepth) : nullptr;
    out->m_UpdateBaseSpan = src.m_UpdateBaseSpan;
    out->m_Count = src.m_Count;
    out->m_Type = src.m_Type;
    out->m_CastType = src.m_CastType;
    out->m_Constant = src.m_Constant;
    out->m_FloatingConstant = src.m_FloatingConstant;
    out->m_Symbol = src.m_Symbol;
    out->m_DynSlot = src.m_DynSlot;
    out->m_Parenthesized = src.m_Parenthesized;
    out->m_RawValueRead = src.m_RawValueRead;
    out->m_RangeIndex = src.m_RangeIndex;
    out->m_RestDefaults = src.m_RestDefaults;
    out->m_Literal = src.m_Literal;
    out->m_TypeArgsOnType = src.m_TypeArgsOnType;
    out->m_SelfSpelled = src.m_SelfSpelled;
    out->m_ParamsPack = src.m_ParamsPack;
    out->m_InferredCapture = src.m_InferredCapture;
    out->m_Autoref = src.m_Autoref;
    out->m_TreeDepth = src.m_TreeDepth;
    out->m_ModuleSegments = src.m_ModuleSegments;
    out->m_TypeArgs = src.m_TypeArgs;
    out->m_OwnerTypeArgs = src.m_OwnerTypeArgs;
    out->m_InstanceCall = src.m_InstanceCall;
    out->m_LinkName = src.m_LinkName;
    out->m_BoundInterface = src.m_BoundInterface;
    out->m_DynInterface = src.m_DynInterface;
    out->m_DynSlotCalls = src.m_DynSlotCalls;
    out->m_BoundArguments = src.m_BoundArguments;
    out->m_BorrowSource = src.m_BorrowSource;
    out->m_BorrowField = src.m_BorrowField;
    out->m_BorrowSourcesMore = src.m_BorrowSourcesMore;
    out->m_PackedAlign = src.m_PackedAlign;
    out->m_BitWidth = src.m_BitWidth;
    out->m_StoreInto = src.m_StoreInto;
    out->m_Wrap = src.m_Wrap;
    out->m_BorrowCarried = src.m_BorrowCarried;
    out->m_IsPlace = src.m_IsPlace;
    out->m_MutablePlace = src.m_MutablePlace;
    out->m_RedundantCast = src.m_RedundantCast;
    out->m_TypeLevelPath = src.m_TypeLevelPath;
    out->m_UnionMember = src.m_UnionMember;
    out->m_Terminates = src.m_Terminates;
    out->m_StatementMatch = src.m_StatementMatch;
    out->m_OperandsFirst = src.m_OperandsFirst;
    out->m_FreshLoan = src.m_FreshLoan;
    out->m_CarriedView = src.m_CarriedView;
    out->m_StoreResult = src.m_StoreResult;
    out->m_MovesOpaqueInputs = src.m_MovesOpaqueInputs;
    out->m_ScopedSpawn = src.m_ScopedSpawn;
    out->m_Interpolation = src.m_Interpolation;
    out->m_Prechecked = src.m_Prechecked;
    out->m_ResultConstructor = src.m_ResultConstructor;
    out->m_LayoutQuery = src.m_LayoutQuery;
    out->m_EmbedPending = src.m_EmbedPending;
    out->m_ContextualCall = src.m_ContextualCall;
    out->m_FieldShorthand = src.m_FieldShorthand;
    out->m_SynthesizedDefaults = src.m_SynthesizedDefaults;
    out->m_FieldNames = src.m_FieldNames;
    out->m_FieldIndices = src.m_FieldIndices;
    return out;
}

auto CloneStmtHeap(const Stmt& src, size_t depth, size_t maxDepth) -> S
{
    CheckDepth(depth, maxDepth);
    auto out = AstPtr<Stmt>::FromHeap(std::make_unique<Stmt>());
    out->m_Kind = src.m_Kind;
    out->m_MutableBinding = src.m_MutableBinding;
    out->m_ValueFirst = src.m_ValueFirst;
    out->m_UnsafeBlock = src.m_UnsafeBlock;
    out->m_IfLetPattern = src.m_IfLetPattern;
    out->m_RangeFor = src.m_RangeFor;
    out->m_ForIn = src.m_ForIn;
    out->m_ForExclusive = src.m_ForExclusive;
    out->m_ForEnumerate = src.m_ForEnumerate;
    out->m_DestructurePart = src.m_DestructurePart;
    out->m_DestructureEnd = src.m_DestructureEnd;
    out->m_ConsumeSelf = src.m_ConsumeSelf;
    out->m_AsyncLet = src.m_AsyncLet;
    out->m_Symbol = src.m_Symbol;
    out->m_LoopDepth = src.m_LoopDepth;
    out->m_Span = src.m_Span;
    out->m_Name = src.m_Name;
    out->m_Op = src.m_Op;
    out->m_Label = src.m_Label;
    out->m_Destructure = src.m_Destructure;
    out->m_ConstFor = src.m_ConstFor;
    out->m_Annotation = src.m_Annotation;
    out->m_Type = src.m_Type;
    out->m_Expr = src.m_Expr ? CloneExprHeap(*src.m_Expr, depth + 1, maxDepth) : nullptr;
    out->m_Condition = src.m_Condition ? CloneExprHeap(*src.m_Condition, depth + 1, maxDepth) : nullptr;
    out->m_Place = src.m_Place ? CloneExprHeap(*src.m_Place, depth + 1, maxDepth) : nullptr;
    out->m_Statements.reserve(src.m_Statements.size());
    for (const auto& sub : src.m_Statements)
    {
        out->m_Statements.push_back(sub ? CloneStmtHeap(*sub, depth + 1, maxDepth) : nullptr);
    }
    out->m_Body = src.m_Body ? CloneStmtHeap(*src.m_Body, depth + 1, maxDepth) : nullptr;
    out->m_Otherwise = src.m_Otherwise ? CloneStmtHeap(*src.m_Otherwise, depth + 1, maxDepth) : nullptr;
    out->m_Init = src.m_Init ? CloneStmtHeap(*src.m_Init, depth + 1, maxDepth) : nullptr;
    out->m_Increment = src.m_Increment ? CloneStmtHeap(*src.m_Increment, depth + 1, maxDepth) : nullptr;
    return out;
}

} // namespace

auto CloneEditorBody(const Stmt& body) -> S
{
    return CloneStmtHeap(body, 0, MaxCloneDepth());
}

auto CloneAstExpr(const Expr& e) -> E
{
    return CloneExprHeap(e, 0, MaxCloneDepth());
}

auto CloneAstStmt(const Stmt& s) -> S
{
    return CloneStmtHeap(s, 0, MaxCloneDepth());
}

auto ToSharedExpr(AstPtr<Expr>&& root) -> std::shared_ptr<Expr>
{
    if (!root)
    {
        return nullptr;
    }
    const size_t k_MaxDepth = MaxCloneDepth();
    if (!root.IsArena() && !ExprHasArenaNodes(root.Get(), 0, k_MaxDepth))
    {
        return std::shared_ptr<Expr>(root.ReleaseHeapRaw());
    }
    const AstArenaPauseGuard k_Pause;
    E cloned = CloneExprHeap(*root, 0, k_MaxDepth);
    root.Reset();
    return std::shared_ptr<Expr>(cloned.ReleaseHeapRaw());
}

} // namespace Agni
