#include "ParsedModuleEquivalence.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/SyntaxTraits.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

using SyntaxCodecInternal::PackTraits;

struct EquivChecker
{
    std::string* m_Mismatch = nullptr;
    std::unordered_map<const Expr*, uint32_t> m_ExprA, m_ExprB;
    std::unordered_map<const Stmt*, uint32_t> m_StmtA, m_StmtB;
    std::unordered_map<const MatchArm*, uint32_t> m_ArmA, m_ArmB;

    [[nodiscard]]
    auto Fail(std::string_view msg) const -> bool
    {
        if (m_Mismatch && m_Mismatch->empty())
        {
            *m_Mismatch = std::string(msg);
        }
        return false;
    }

    template <typename T>
    auto EqVal(const T& x, const T& y, std::string_view label) const -> bool
    {
        if (x == y)
        {
            return true;
        }
        return Fail(label);
    }

    [[nodiscard]]
    auto EqSpan(const Span& x, const Span& y, std::string_view label) const -> bool
    {
        return (x.m_Start == y.m_Start && x.m_End == y.m_End) ? true : Fail(label);
    }

    [[nodiscard]]
    auto EqTargetPred(const TargetPredicate& x, const TargetPredicate& y) const -> bool
    {
        if (x.m_Kind != y.m_Kind || x.m_Predicate != y.m_Predicate || x.m_Value != y.m_Value ||
            x.m_Span.m_Start != y.m_Span.m_Start || x.m_Span.m_End != y.m_Span.m_End ||
            x.m_Children.size() != y.m_Children.size())
        {
            return Fail("TargetPredicate mismatch");
        }
        for (size_t i = 0; i < x.m_Children.size(); ++i)
        {
            if (!EqTargetPred(x.m_Children[i], y.m_Children[i]))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]]
    auto EqTargetPreds(const std::vector<TargetPredicate>& x, const std::vector<TargetPredicate>& y) const -> bool
    {
        if (x.size() != y.size())
        {
            return Fail("target_conditions size mismatch");
        }
        for (size_t i = 0; i < x.size(); ++i)
        {
            if (!EqTargetPred(x[i], y[i]))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]]
    auto EqBuiltinAnns(const std::vector<BuiltinAnnotation>& x, const std::vector<BuiltinAnnotation>& y) const -> bool
    {
        if (x.size() != y.size())
        {
            return Fail("BuiltinAnnotation size mismatch");
        }
        for (size_t i = 0; i < x.size(); ++i)
        {
            const auto& a = x[i];
            const auto& b = y[i];
            if (a.m_Space != b.m_Space || a.m_Name != b.m_Name || a.m_Number != b.m_Number || a.m_Text != b.m_Text ||
                a.m_Span.m_Start != b.m_Span.m_Start || a.m_Span.m_End != b.m_Span.m_End ||
                a.m_MoreTexts != b.m_MoreTexts || a.m_Constant != b.m_Constant ||
                a.m_ConstantSpan.m_Start != b.m_ConstantSpan.m_Start ||
                a.m_ConstantSpan.m_End != b.m_ConstantSpan.m_End)
            {
                return Fail("BuiltinAnnotation mismatch");
            }
        }
        return true;
    }

    auto EqUserAnns(const std::vector<UserAnnotation>& x, const std::vector<UserAnnotation>& y) -> bool
    {
        if (x.size() != y.size())
        {
            return Fail("UserAnnotation size mismatch");
        }
        for (size_t i = 0; i < x.size(); ++i)
        {
            const auto& a = x[i];
            const auto& b = y[i];
            if (a.m_Path != b.m_Path || a.m_SegmentSpans.size() != b.m_SegmentSpans.size() ||
                a.m_PathSpan.m_Start != b.m_PathSpan.m_Start || a.m_PathSpan.m_End != b.m_PathSpan.m_End ||
                a.m_Span.m_Start != b.m_Span.m_Start || a.m_Span.m_End != b.m_Span.m_End ||
                a.m_ResolvedStruct != b.m_ResolvedStruct || a.m_CanonicalValue != b.m_CanonicalValue ||
                a.m_DisplayValue != b.m_DisplayValue)
            {
                return Fail("UserAnnotation field mismatch");
            }
            for (size_t k = 0; k < a.m_SegmentSpans.size(); ++k)
            {
                if (!EqSpan(a.m_SegmentSpans[k], b.m_SegmentSpans[k], "segment_span"))
                {
                    return false;
                }
            }
            if (!EqOptExpr(a.m_Init.get(), b.m_Init.get()) || !EqOptExpr(a.m_Evaluated.get(), b.m_Evaluated.get()))
            {
                return false;
            }
        }
        return true;
    }

    auto EqTypeArgs(const TypeArguments* x, const TypeArguments* y) -> bool
    {
        if ((x == nullptr) != (y == nullptr))
        {
            return Fail("TypeArguments null mismatch");
        }
        if (!x)
        {
            return true;
        }
        if (x->size() != y->size())
        {
            return Fail("TypeArguments size mismatch");
        }
        for (size_t i = 0; i < x->size(); ++i)
        {
            const auto& a = (*x)[i];
            const auto& b = (*y)[i];
            if (!EqType(a.m_Type, b.m_Type) || !EqOptExpr(a.m_Value.get(), b.m_Value.get()) ||
                !EqSpan(a.m_Span, b.m_Span, "TypeArgument.span") || a.m_Resolved != b.m_Resolved)
            {
                return false;
            }
        }
        return true;
    }

    auto EqType(const Type& a, const Type& b) -> bool
    {
        if (a.m_Form != b.m_Form || a.m_SelfSpelled != b.m_SelfSpelled || a.m_ShareQualified != b.m_ShareQualified ||
            a.m_ParameterScope != b.m_ParameterScope || a.m_Name != b.m_Name || a.m_Length != b.m_Length ||
            a.m_LengthText != b.m_LengthText || a.m_Spelling != b.m_Spelling)
        {
            return Fail("Type leaf mismatch");
        }
        if (!EqOptExpr(a.m_LengthExpr.get(), b.m_LengthExpr.get()))
        {
            return false;
        }
        if ((a.m_Element == nullptr) != (b.m_Element == nullptr) ||
            (a.m_Element && !EqType(*a.m_Element, *b.m_Element)))
        {
            return Fail("Type.element mismatch");
        }
        if ((a.m_Error == nullptr) != (b.m_Error == nullptr) || (a.m_Error && !EqType(*a.m_Error, *b.m_Error)))
        {
            return Fail("Type.error mismatch");
        }
        if ((a.m_Traits == nullptr) != (b.m_Traits == nullptr) ||
            (a.m_Traits && PackTraits(*a.m_Traits) != PackTraits(*b.m_Traits)))
        {
            return Fail("Type.traits mismatch");
        }
        if (!EqTypeArgs(a.m_Args.get(), b.m_Args.get()))
        {
            return false;
        }
        if ((a.m_Params == nullptr) != (b.m_Params == nullptr))
        {
            return Fail("Type.params null mismatch");
        }
        if (a.m_Params)
        {
            if (a.m_Params->size() != b.m_Params->size())
            {
                return Fail("Type.params size mismatch");
            }
            for (size_t i = 0; i < a.m_Params->size(); ++i)
            {
                if (!EqType((*a.m_Params)[i], (*b.m_Params)[i]))
                {
                    return false;
                }
            }
        }
        return true;
    }

    auto EqOptType(const OptionalType& a, const OptionalType& b) -> bool
    {
        if (a.HasValue() != b.HasValue())
        {
            return Fail("OptionalType presence mismatch");
        }
        return !a || EqType(*a, *b);
    }

    auto EqGenericParams(const std::vector<GenericParam>& a, const std::vector<GenericParam>& b) -> bool
    {
        if (a.size() != b.size())
        {
            return Fail("GenericParams size mismatch");
        }
        for (size_t i = 0; i < a.size(); ++i)
        {
            const auto& x = a[i];
            const auto& y = b[i];
            if (x.m_Name != y.m_Name || !EqSpan(x.m_Span, y.m_Span, "GenericParam.span") || x.m_Bounds != y.m_Bounds ||
                !EqOptType(x.m_ConstType, y.m_ConstType) || x.m_Linear != y.m_Linear || x.m_Ref != y.m_Ref ||
                !EqOptType(x.m_DefaultType, y.m_DefaultType) || !EqType(x.m_Type, y.m_Type) ||
                x.m_CopyBound != y.m_CopyBound || x.m_LinearBound != y.m_LinearBound ||
                x.m_PlainBound != y.m_PlainBound || x.m_ShareBound != y.m_ShareBound ||
                x.m_TransferBound != y.m_TransferBound || x.m_ReloadSafeBound != y.m_ReloadSafeBound ||
                x.m_RecordBound != y.m_RecordBound || x.m_EnumBound != y.m_EnumBound ||
                x.m_NoDropBound != y.m_NoDropBound || x.m_OwnedBound != y.m_OwnedBound ||
                x.m_FnBoundMutable != y.m_FnBoundMutable || x.m_FnBoundOnce != y.m_FnBoundOnce ||
                x.m_FnBoundLending != y.m_FnBoundLending || x.m_RequiresResultFree != y.m_RequiresResultFree ||
                x.m_RequiresSharedBorrows != y.m_RequiresSharedBorrows || !EqOptType(x.m_FnBound, y.m_FnBound) ||
                !EqOptType(x.m_FnSignature, y.m_FnSignature) || x.m_BoundArgs.size() != y.m_BoundArgs.size() ||
                x.m_InterfaceArgs.size() != y.m_InterfaceArgs.size() ||
                !EqGenericParams(x.m_Projections, y.m_Projections))
            {
                return Fail("GenericParam mismatch");
            }
            for (size_t j = 0; j < x.m_BoundArgs.size(); ++j)
            {
                if (!EqTypeArgs(x.m_BoundArgs[j].get(), y.m_BoundArgs[j].get()))
                {
                    return false;
                }
            }
            for (size_t j = 0; j < x.m_InterfaceArgs.size(); ++j)
            {
                if (x.m_InterfaceArgs[j].size() != y.m_InterfaceArgs[j].size())
                {
                    return Fail("interface_args size mismatch");
                }
                for (size_t k = 0; k < x.m_InterfaceArgs[j].size(); ++k)
                {
                    if (!EqType(x.m_InterfaceArgs[j][k], y.m_InterfaceArgs[j][k]))
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    auto EqMatchPattern(const MatchPattern& x, const MatchPattern& y) -> bool
    {
        if (x.m_Kind != y.m_Kind || !EqSpan(x.m_Span, y.m_Span, "MatchPattern.span") || x.m_Name != y.m_Name ||
            !EqOptType(x.m_StructType, y.m_StructType) || x.m_Entries.size() != y.m_Entries.size() ||
            x.m_Values.size() != y.m_Values.size() || x.m_BoolVal != y.m_BoolVal || x.m_Arity != y.m_Arity ||
            x.m_Rest != y.m_Rest)
        {
            return Fail("MatchPattern mismatch");
        }
        for (size_t i = 0; i < x.m_Entries.size(); ++i)
        {
            const auto& ex = x.m_Entries[i];
            const auto& ey = y.m_Entries[i];
            if (ex.m_Key != ey.m_Key || !EqSpan(ex.m_Span, ey.m_Span, "MatchPattern.entry.span") ||
                (ex.m_Sub == nullptr) != (ey.m_Sub == nullptr) || (ex.m_Sub && !EqMatchPattern(*ex.m_Sub, *ey.m_Sub)))
            {
                return Fail("MatchPattern.entry mismatch");
            }
        }
        for (size_t i = 0; i < x.m_Values.size(); ++i)
        {
            if (!EqOptExpr(x.m_Values[i].m_Low.Get(), y.m_Values[i].m_Low.Get()) ||
                !EqOptExpr(x.m_Values[i].m_High.Get(), y.m_Values[i].m_High.Get()) ||
                !EqSpan(x.m_Values[i].m_Span, y.m_Values[i].m_Span, "MatchValuePattern.span") ||
                x.m_Values[i].m_Exclusive != y.m_Values[i].m_Exclusive)
            {
                return Fail("MatchValuePattern mismatch");
            }
        }
        return true;
    }

    auto EqMatchArm(const MatchArm& x, const MatchArm& y) -> bool
    {
        m_ArmA.emplace(&x, static_cast<uint32_t>(m_ArmA.size()));
        m_ArmB.emplace(&y, static_cast<uint32_t>(m_ArmB.size()));
        if (!EqSpan(x.m_Span, y.m_Span, "MatchArm.span") || x.m_Variant != y.m_Variant || x.m_Fields != y.m_Fields ||
            x.m_Bindings != y.m_Bindings || x.m_FieldIndices != y.m_FieldIndices || x.m_Symbols != y.m_Symbols ||
            x.m_Types.size() != y.m_Types.size() || x.m_VariantIndex != y.m_VariantIndex ||
            x.m_Wildcard != y.m_Wildcard || x.m_Terminates != y.m_Terminates || x.m_Positional != y.m_Positional ||
            x.m_IsStructPattern != y.m_IsStructPattern || x.m_OrGroup != y.m_OrGroup ||
            x.m_Alternatives.size() != y.m_Alternatives.size() || x.m_Values.size() != y.m_Values.size() ||
            (x.m_Pattern == nullptr) != (y.m_Pattern == nullptr) ||
            x.m_PayloadPatterns.size() != y.m_PayloadPatterns.size())
        {
            return Fail("MatchArm mismatch");
        }
        for (size_t i = 0; i < x.m_Types.size(); ++i)
        {
            if (!EqType(x.m_Types[i], y.m_Types[i]))
            {
                return false;
            }
        }
        for (size_t i = 0; i < x.m_Values.size(); ++i)
        {
            if (!EqOptExpr(x.m_Values[i].m_Low.Get(), y.m_Values[i].m_Low.Get()) ||
                !EqOptExpr(x.m_Values[i].m_High.Get(), y.m_Values[i].m_High.Get()) ||
                !EqSpan(x.m_Values[i].m_Span, y.m_Values[i].m_Span, "arm.vp.span") ||
                x.m_Values[i].m_Exclusive != y.m_Values[i].m_Exclusive)
            {
                return Fail("MatchArm.value mismatch");
            }
        }
        if (x.m_Pattern && !EqMatchPattern(*x.m_Pattern, *y.m_Pattern))
        {
            return false;
        }
        for (size_t i = 0; i < x.m_PayloadPatterns.size(); ++i)
        {
            if ((x.m_PayloadPatterns[i] == nullptr) != (y.m_PayloadPatterns[i] == nullptr) ||
                (x.m_PayloadPatterns[i] && !EqMatchPattern(*x.m_PayloadPatterns[i], *y.m_PayloadPatterns[i])))
            {
                return Fail("MatchArm.payload_pattern mismatch");
            }
        }
        for (size_t i = 0; i < x.m_Alternatives.size(); ++i)
        {
            const auto& ax = x.m_Alternatives[i];
            const auto& ay = y.m_Alternatives[i];
            if (!EqSpan(ax.m_Span, ay.m_Span, "MatchArm.alt.span") || ax.m_Variant != ay.m_Variant ||
                ax.m_Fields != ay.m_Fields || ax.m_Bindings != ay.m_Bindings || ax.m_Positional != ay.m_Positional ||
                ax.m_PayloadPatterns.size() != ay.m_PayloadPatterns.size())
            {
                return Fail("MatchArm.alternative mismatch");
            }
            for (size_t j = 0; j < ax.m_PayloadPatterns.size(); ++j)
            {
                if ((ax.m_PayloadPatterns[j] == nullptr) != (ay.m_PayloadPatterns[j] == nullptr) ||
                    (ax.m_PayloadPatterns[j] && !EqMatchPattern(*ax.m_PayloadPatterns[j], *ay.m_PayloadPatterns[j])))
                {
                    return Fail("MatchArm.alt.payload_pattern mismatch");
                }
            }
        }
        return EqOptExpr(x.m_Guard.Get(), y.m_Guard.Get()) && EqOptExpr(x.m_Expr.Get(), y.m_Expr.Get()) &&
               EqOptStmt(x.m_Body.Get(), y.m_Body.Get()) && EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions);
    }

    auto EqOptExpr(const Expr* x, const Expr* y) -> bool
    {
        if ((x == nullptr) != (y == nullptr))
        {
            return Fail("Expr null mismatch");
        }
        if (!x)
        {
            return true;
        }
        m_ExprA.emplace(x, static_cast<uint32_t>(m_ExprA.size()));
        m_ExprB.emplace(y, static_cast<uint32_t>(m_ExprB.size()));
        if (x->m_Kind != y->m_Kind || x->m_Literal != y->m_Literal || !EqSpan(x->m_Span, y->m_Span, "Expr.span") ||
            x->m_Text != y->m_Text || x->m_Symbol != y->m_Symbol || x->m_DynSlot != y->m_DynSlot ||
            x->m_Wrap != y->m_Wrap || x->m_Parenthesized != y->m_Parenthesized ||
            x->m_RawValueRead != y->m_RawValueRead || x->m_RangeIndex != y->m_RangeIndex ||
            x->m_RestDefaults != y->m_RestDefaults || x->m_TypeArgsOnType != y->m_TypeArgsOnType ||
            x->m_SelfSpelled != y->m_SelfSpelled || x->m_ParamsPack != y->m_ParamsPack ||
            x->m_BorrowCarried != y->m_BorrowCarried || x->m_IsPlace != y->m_IsPlace ||
            x->m_MutablePlace != y->m_MutablePlace || x->m_RedundantCast != y->m_RedundantCast ||
            x->m_UnionMember != y->m_UnionMember || x->m_Terminates != y->m_Terminates ||
            x->m_StatementMatch != y->m_StatementMatch || x->m_OperandsFirst != y->m_OperandsFirst ||
            x->m_FreshLoan != y->m_FreshLoan || x->m_CarriedView != y->m_CarriedView ||
            x->m_StoreResult != y->m_StoreResult || x->m_MovesOpaqueInputs != y->m_MovesOpaqueInputs ||
            x->m_Autoref != y->m_Autoref || x->m_ScopedSpawn != y->m_ScopedSpawn ||
            x->m_Interpolation != y->m_Interpolation || x->m_Prechecked != y->m_Prechecked ||
            x->m_ResultConstructor != y->m_ResultConstructor || x->m_LayoutQuery != y->m_LayoutQuery ||
            x->m_EmbedPending != y->m_EmbedPending || x->m_TypeLevelPath != y->m_TypeLevelPath ||
            x->m_ContextualCall != y->m_ContextualCall || x->m_FieldShorthand != y->m_FieldShorthand ||
            x->m_SynthesizedDefaults != y->m_SynthesizedDefaults || x->m_TreeDepth != y->m_TreeDepth ||
            x->m_ModuleSegments != y->m_ModuleSegments || x->m_LinkName != y->m_LinkName ||
            x->m_PackedAlign != y->m_PackedAlign || x->m_BitWidth != y->m_BitWidth ||
            x->m_BorrowSource != y->m_BorrowSource || x->m_BorrowField != y->m_BorrowField ||
            x->m_FieldNames != y->m_FieldNames || x->m_FieldIndices != y->m_FieldIndices ||
            x->m_Args.size() != y->m_Args.size() || x->m_Arms.size() != y->m_Arms.size())
        {
            return Fail("Expr field mismatch");
        }
        if (static_cast<bool>(x->m_Constant) != static_cast<bool>(y->m_Constant) ||
            (x->m_Constant && *x->m_Constant != *y->m_Constant))
        {
            return Fail("Expr.constant mismatch");
        }
        if (x->m_FloatingConstant.has_value() != y->m_FloatingConstant.has_value())
        {
            return Fail("Expr.floating_constant presence mismatch");
        }
        if (x->m_FloatingConstant)
        {
            uint64_t ba = 0;
            uint64_t bb = 0;
            std::memcpy(&ba, &*x->m_FloatingConstant, sizeof(ba));
            std::memcpy(&bb, &*y->m_FloatingConstant, sizeof(bb));
            if (ba != bb)
            {
                return Fail("Expr.floating_constant bits mismatch");
            }
        }
        if ((x->m_BoundArguments == nullptr) != (y->m_BoundArguments == nullptr))
        {
            return Fail("Expr.bound_arguments null mismatch");
        }
        if (x->m_BoundArguments)
        {
            if (x->m_BoundArguments->size() != y->m_BoundArguments->size())
            {
                return Fail("Expr.bound_arguments size mismatch");
            }
            for (size_t i = 0; i < x->m_BoundArguments->size(); ++i)
            {
                if (!EqType((*x->m_BoundArguments)[i], (*y->m_BoundArguments)[i]))
                {
                    return false;
                }
            }
        }
        if ((x->m_BorrowSourcesMore == nullptr) != (y->m_BorrowSourcesMore == nullptr) ||
            (x->m_BorrowSourcesMore && *x->m_BorrowSourcesMore != *y->m_BorrowSourcesMore))
        {
            return Fail("Expr.borrow_sources_more mismatch");
        }
        if (!EqType(x->m_Type, y->m_Type) || x->m_CastType.Present() != y->m_CastType.Present() ||
            (x->m_CastType.Present() && !EqType(x->m_CastType.Get(), y->m_CastType.Get())) ||
            !EqTypeArgs(x->m_TypeArgs.get(), y->m_TypeArgs.get()) ||
            !EqTypeArgs(x->m_OwnerTypeArgs.get(), y->m_OwnerTypeArgs.get()) ||
            !EqOptExpr(x->m_Count.get(), y->m_Count.get()))
        {
            return false;
        }
        for (size_t i = 0; i < x->m_Args.size(); ++i)
        {
            if (!EqOptExpr(x->m_Args[i].Get(), y->m_Args[i].Get()))
            {
                return false;
            }
        }
        for (size_t i = 0; i < x->m_Arms.size(); ++i)
        {
            if ((x->m_Arms[i] == nullptr) != (y->m_Arms[i] == nullptr) ||
                (x->m_Arms[i] && !EqMatchArm(*x->m_Arms[i], *y->m_Arms[i])))
            {
                return false;
            }
        }
        if (!EqOptExpr(x->m_UpdateBase.Get(), y->m_UpdateBase.Get()) ||
            (x->m_UpdateBase && !EqSpan(x->m_UpdateBaseSpan, y->m_UpdateBaseSpan, "Expr.update_base_span")))
        {
            return false;
        }
        return true;
    }

    auto EqOptStmt(const Stmt* x, const Stmt* y) -> bool
    {
        if ((x == nullptr) != (y == nullptr))
        {
            return Fail("Stmt null mismatch");
        }
        if (!x)
        {
            return true;
        }
        m_StmtA.emplace(x, static_cast<uint32_t>(m_StmtA.size()));
        m_StmtB.emplace(y, static_cast<uint32_t>(m_StmtB.size()));
        if (x->m_Kind != y->m_Kind || x->m_MutableBinding != y->m_MutableBinding ||
            x->m_ValueFirst != y->m_ValueFirst || x->m_UnsafeBlock != y->m_UnsafeBlock ||
            x->m_IfLetPattern != y->m_IfLetPattern || x->m_RangeFor != y->m_RangeFor || x->m_ForIn != y->m_ForIn ||
            x->m_ForExclusive != y->m_ForExclusive || x->m_ForEnumerate != y->m_ForEnumerate ||
            x->m_DestructurePart != y->m_DestructurePart || x->m_DestructureEnd != y->m_DestructureEnd ||
            x->m_ConsumeSelf != y->m_ConsumeSelf || x->m_AsyncLet != y->m_AsyncLet || x->m_Symbol != y->m_Symbol ||
            x->m_LoopDepth != y->m_LoopDepth || !EqSpan(x->m_Span, y->m_Span, "Stmt.span") || x->m_Name != y->m_Name ||
            x->m_Op != y->m_Op || x->m_Label != y->m_Label ||
            (x->m_Destructure == nullptr) != (y->m_Destructure == nullptr) ||
            (x->m_ConstFor == nullptr) != (y->m_ConstFor == nullptr) || !EqOptType(x->m_Annotation, y->m_Annotation) ||
            !EqType(x->m_Type, y->m_Type) || x->m_Statements.size() != y->m_Statements.size())
        {
            return Fail("Stmt field mismatch");
        }
        if (x->m_Destructure)
        {
            const auto& dx = *x->m_Destructure;
            const auto& dy = *y->m_Destructure;
            if (!EqType(dx.m_Type, dy.m_Type) || dx.m_Fields != dy.m_Fields || dx.m_Names != dy.m_Names ||
                dx.m_Spans.size() != dy.m_Spans.size() || dx.m_Indices != dy.m_Indices || dx.m_Arity != dy.m_Arity ||
                dx.m_Rest != dy.m_Rest || dx.m_Tuple != dy.m_Tuple || dx.m_AllowRef != dy.m_AllowRef)
            {
                return Fail("Stmt.destructure mismatch");
            }
            for (size_t i = 0; i < dx.m_Spans.size(); ++i)
            {
                if (!EqSpan(dx.m_Spans[i], dy.m_Spans[i], "Stmt.destructure.span"))
                {
                    return false;
                }
            }
        }
        if (x->m_ConstFor)
        {
            const auto& cx = *x->m_ConstFor;
            const auto& cy = *y->m_ConstFor;
            if (cx.m_Kind != cy.m_Kind || cx.m_VarName != cy.m_VarName ||
                !EqSpan(cx.m_VarSpan, cy.m_VarSpan, "const_for.var_span") || cx.m_ParamName != cy.m_ParamName ||
                !EqGenericParams(cx.m_Bounds, cy.m_Bounds) || cx.m_PrefixTypes.size() != cy.m_PrefixTypes.size() ||
                !EqType(cx.m_TargetType, cy.m_TargetType) || !EqType(cx.m_FieldType, cy.m_FieldType) ||
                cx.m_ParentVariantSymbol != cy.m_ParentVariantSymbol)
            {
                return Fail("Stmt.const_for mismatch");
            }
            for (size_t i = 0; i < cx.m_PrefixTypes.size(); ++i)
            {
                if (!EqType(cx.m_PrefixTypes[i], cy.m_PrefixTypes[i]))
                {
                    return false;
                }
            }
        }
        if (!EqOptExpr(x->m_Expr.Get(), y->m_Expr.Get()) || !EqOptExpr(x->m_Condition.Get(), y->m_Condition.Get()) ||
            !EqOptExpr(x->m_Place.Get(), y->m_Place.Get()))
        {
            return false;
        }
        for (size_t i = 0; i < x->m_Statements.size(); ++i)
        {
            if (!EqOptStmt(x->m_Statements[i].Get(), y->m_Statements[i].Get()))
            {
                return false;
            }
        }
        return EqOptStmt(x->m_Body.Get(), y->m_Body.Get()) && EqOptStmt(x->m_Otherwise.Get(), y->m_Otherwise.Get()) &&
               EqOptStmt(x->m_Init.Get(), y->m_Init.Get()) && EqOptStmt(x->m_Increment.Get(), y->m_Increment.Get());
    }

    auto EqFunction(const Function& a, const Function& b) -> bool
    {
        if (a.m_Name != b.m_Name || a.m_LinkName != b.m_LinkName || !EqBuiltinAnns(a.m_Annotations, b.m_Annotations) ||
            !EqUserAnns(a.m_UserAnnotations, b.m_UserAnnotations) || a.m_InlineHint != b.m_InlineHint ||
            a.m_DestructorTarget != b.m_DestructorTarget || a.m_BorrowFrom != b.m_BorrowFrom ||
            a.m_BorrowFromFields != b.m_BorrowFromFields || a.m_BorrowField != b.m_BorrowField || a.m_Abi != b.m_Abi ||
            a.m_DynSlot != b.m_DynSlot || a.m_BorrowSource != b.m_BorrowSource ||
            a.m_BorrowFromMore != b.m_BorrowFromMore ||
            !EqSpan(a.m_ReceiverViewSpan, b.m_ReceiverViewSpan, "fn.rv_span") ||
            a.m_ReceiverViewEntries != b.m_ReceiverViewEntries || !EqSpan(a.m_Span, b.m_Span, "fn.span") ||
            a.m_PublicSymbol != b.m_PublicSymbol || a.m_Receiver != b.m_Receiver ||
            a.m_UnsafeFunction != b.m_UnsafeFunction || a.m_ConstFn != b.m_ConstFn ||
            a.m_PackageOnly != b.m_PackageOnly || a.m_NeverResult != b.m_NeverResult ||
            a.m_AsyncFunction != b.m_AsyncFunction || a.m_CAbi != b.m_CAbi || a.m_CVariadic != b.m_CVariadic ||
            a.m_Builtin != b.m_Builtin || a.m_HasDefaultBody != b.m_HasDefaultBody ||
            a.m_ExpressionBody != b.m_ExpressionBody || a.m_InferClosureResult != b.m_InferClosureResult ||
            a.m_Closure != b.m_Closure || a.m_ClosureOuter != b.m_ClosureOuter ||
            a.m_ClosureMoves != b.m_ClosureMoves || a.m_Test != b.m_Test || a.m_TestSerial != b.m_TestSerial ||
            a.m_Bench != b.m_Bench || a.m_PanicHook != b.m_PanicHook || a.m_TestName != b.m_TestName ||
            a.m_TestPanics != b.m_TestPanics || a.m_TestTags != b.m_TestTags ||
            !EqSpan(a.m_LazyBody, b.m_LazyBody, "fn.lazy_body") || !EqSpan(a.m_Doc, b.m_Doc, "fn.doc") ||
            !EqGenericParams(a.m_Generics, b.m_Generics) || !EqGenericParams(a.m_OwnerBounds, b.m_OwnerBounds) ||
            !EqSpan(a.m_OwnerBoundsSpan, b.m_OwnerBoundsSpan, "fn.ob_span") || a.m_OwnerGenerics != b.m_OwnerGenerics ||
            !EqOptType(a.m_MethodType, b.m_MethodType) || !EqOptType(a.m_ReceiverPath, b.m_ReceiverPath) ||
            !EqOptType(a.m_ConformanceQualifier, b.m_ConformanceQualifier) || !EqType(a.m_Result, b.m_Result) ||
            a.m_Parameters.size() != b.m_Parameters.size() || a.m_ReplacesParameters != b.m_ReplacesParameters ||
            !EqTargetPreds(a.m_TargetConditions, b.m_TargetConditions))
        {
            return Fail("Function field mismatch");
        }
        for (size_t i = 0; i < a.m_Parameters.size(); ++i)
        {
            const auto& px = a.m_Parameters[i];
            const auto& py = b.m_Parameters[i];
            if (px.m_Name != py.m_Name || !EqType(px.m_Type, py.m_Type) ||
                !EqSpan(px.m_Span, py.m_Span, "Param.span") || px.m_MutableBinding != py.m_MutableBinding ||
                px.m_Symbol != py.m_Symbol || px.m_RawAddress != py.m_RawAddress || px.m_Params != py.m_Params ||
                px.m_Pinning != py.m_Pinning || px.m_HasDefault != py.m_HasDefault ||
                (px.m_HasDefault && (!EqSpan(px.m_DefaultSpan, py.m_DefaultSpan, "Param.default_span") ||
                                     !EqOptExpr(px.m_DefaultExpr.get(), py.m_DefaultExpr.get()))))
            {
                return Fail("Parameter mismatch");
            }
        }
        return EqOptStmt(a.m_Body.Get(), b.m_Body.Get());
    }

    auto EqField(const Field& a, const Field& b) -> bool
    {
        return a.m_Name == b.m_Name && EqType(a.m_Type, b.m_Type) && EqSpan(a.m_Span, b.m_Span, "Field.span") &&
               a.m_PublicSymbol == b.m_PublicSymbol && a.m_PackageOnly == b.m_PackageOnly &&
               EqSpan(a.m_Doc, b.m_Doc, "Field.doc") && EqBuiltinAnns(a.m_Annotations, b.m_Annotations) &&
               EqUserAnns(a.m_UserAnnotations, b.m_UserAnnotations) && a.m_HasDefault == b.m_HasDefault;
    }

    auto EqModule(const Module& a, const Module& b) -> bool
    {
        if (a.m_Name != b.m_Name || !EqSpan(a.m_DeclaredStdRoot, b.m_DeclaredStdRoot, "std_root") ||
            !EqSpan(a.m_Doc, b.m_Doc, "Module.doc") || a.m_Inactive != b.m_Inactive ||
            a.m_LanguageMode != b.m_LanguageMode || a.m_Functions.size() != b.m_Functions.size() ||
            a.m_Constants.size() != b.m_Constants.size() || a.m_Aliases.size() != b.m_Aliases.size() ||
            a.m_Imports.size() != b.m_Imports.size() || a.m_Structures.size() != b.m_Structures.size() ||
            a.m_Enumerations.size() != b.m_Enumerations.size() || a.m_Globals.size() != b.m_Globals.size() ||
            a.m_Interfaces.size() != b.m_Interfaces.size() || a.m_StdOnly.size() != b.m_StdOnly.size() ||
            a.m_PkgOnly.size() != b.m_PkgOnly.size() || a.m_Conformances.size() != b.m_Conformances.size() ||
            a.m_AssociatedDefinitions.size() != b.m_AssociatedDefinitions.size() ||
            a.m_ExplicitOwnerArgs.size() != b.m_ExplicitOwnerArgs.size() ||
            a.m_StaticAsserts.size() != b.m_StaticAsserts.size() || a.m_ConditionInputs != b.m_ConditionInputs ||
            !EqTargetPreds(a.m_TargetConditions, b.m_TargetConditions) || a.m_Embeds.size() != b.m_Embeds.size() ||
            a.m_ConditionBlocks.size() != b.m_ConditionBlocks.size())
        {
            return Fail("Module top-level field or count mismatch");
        }
        for (size_t i = 0; i < a.m_Functions.size(); ++i)
        {
            if (!EqFunction(a.m_Functions[i], b.m_Functions[i]))
            {
                return false;
            }
        }
        for (size_t i = 0; i < a.m_Constants.size(); ++i)
        {
            const auto& x = a.m_Constants[i];
            const auto& y = b.m_Constants[i];
            if (x.m_Name != y.m_Name || x.m_LinkName != y.m_LinkName || !EqType(x.m_Type, y.m_Type) ||
                !EqOptExpr(x.m_Expr.Get(), y.m_Expr.Get()) || !EqSpan(x.m_Span, y.m_Span, "Constant.span") ||
                x.m_PublicSymbol != y.m_PublicSymbol || x.m_Symbol != y.m_Symbol ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) || x.m_Poisoned != y.m_Poisoned ||
                x.m_Placeholder != y.m_Placeholder || x.m_Late != y.m_Late || !EqSpan(x.m_Doc, y.m_Doc, "Constant.doc"))
            {
                return Fail("Constant mismatch");
            }
        }
        for (size_t i = 0; i < a.m_Aliases.size(); ++i)
        {
            const auto& x = a.m_Aliases[i];
            const auto& y = b.m_Aliases[i];
            if (x.m_Name != y.m_Name || !EqType(x.m_Target, y.m_Target) ||
                !EqSpan(x.m_Span, y.m_Span, "TypeAlias.span") || x.m_PublicSymbol != y.m_PublicSymbol ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) ||
                !EqGenericParams(x.m_Generics, y.m_Generics) || !EqOptType(x.m_Resolved, y.m_Resolved) ||
                !EqSpan(x.m_Doc, y.m_Doc, "TypeAlias.doc"))
            {
                return Fail("TypeAlias mismatch");
            }
        }
        for (size_t i = 0; i < a.m_Imports.size(); ++i)
        {
            const auto& x = a.m_Imports[i];
            const auto& y = b.m_Imports[i];
            if (x.m_Path != y.m_Path || x.m_Alias != y.m_Alias || !EqSpan(x.m_Span, y.m_Span, "Import.span") ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) || x.m_PublicSymbol != y.m_PublicSymbol ||
                x.m_CHeader != y.m_CHeader)
            {
                return Fail("Import mismatch");
            }
        }
        for (size_t i = 0; i < a.m_Structures.size(); ++i)
        {
            const auto& x = a.m_Structures[i];
            const auto& y = b.m_Structures[i];
            if (x.m_Name != y.m_Name || x.m_ModuleName != y.m_ModuleName ||
                !EqSpan(x.m_Span, y.m_Span, "Structure.span") || !EqSpan(x.m_Doc, y.m_Doc, "Structure.doc") ||
                !EqType(x.m_Type, y.m_Type) || x.m_Fields.size() != y.m_Fields.size() ||
                !EqGenericParams(x.m_Generics, y.m_Generics) ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) ||
                !EqBuiltinAnns(x.m_Annotations, y.m_Annotations) ||
                !EqUserAnns(x.m_UserAnnotations, y.m_UserAnnotations) || x.m_PublicSymbol != y.m_PublicSymbol ||
                x.m_CLayout != y.m_CLayout || x.m_Reflect != y.m_Reflect || x.m_CUnion != y.m_CUnion ||
                x.m_RefStruct != y.m_RefStruct || x.m_Tuple != y.m_Tuple || x.m_Linear != y.m_Linear ||
                x.m_Distinct != y.m_Distinct || x.m_CEnum != y.m_CEnum || x.m_COpaque != y.m_COpaque ||
                x.m_UnsafeShare != y.m_UnsafeShare || x.m_UnsafeTransfer != y.m_UnsafeTransfer ||
                x.m_UnsafeReloadSafe != y.m_UnsafeReloadSafe || x.m_CEnumMembers.size() != y.m_CEnumMembers.size())
            {
                return Fail("Structure mismatch");
            }
            for (size_t j = 0; j < x.m_Fields.size(); ++j)
            {
                if (!EqField(x.m_Fields[j], y.m_Fields[j]))
                {
                    return false;
                }
            }
            for (size_t j = 0; j < x.m_CEnumMembers.size(); ++j)
            {
                if (x.m_CEnumMembers[j].m_Name != y.m_CEnumMembers[j].m_Name ||
                    x.m_CEnumMembers[j].m_Value != y.m_CEnumMembers[j].m_Value ||
                    !EqSpan(x.m_CEnumMembers[j].m_Span, y.m_CEnumMembers[j].m_Span, "ce.span"))
                {
                    return Fail("CEnumMember mismatch");
                }
            }
        }
        for (size_t i = 0; i < a.m_Enumerations.size(); ++i)
        {
            const auto& x = a.m_Enumerations[i];
            const auto& y = b.m_Enumerations[i];
            if (x.m_Name != y.m_Name || x.m_ModuleName != y.m_ModuleName || !EqType(x.m_Type, y.m_Type) ||
                !EqSpan(x.m_Span, y.m_Span, "Enum.span") || x.m_PublicSymbol != y.m_PublicSymbol ||
                !EqOptType(x.m_ReprType, y.m_ReprType) || !EqSpan(x.m_ReprSpan, y.m_ReprSpan, "Enum.repr_span") ||
                !EqOptType(x.m_ColonSingleTarget, y.m_ColonSingleTarget) ||
                (x.m_ColonSingleTarget.HasValue() &&
                 !EqSpan(x.m_ColonSingleSpan, y.m_ColonSingleSpan, "Enum.colon_single_span")) ||
                x.m_Variants.size() != y.m_Variants.size() || !EqBuiltinAnns(x.m_Annotations, y.m_Annotations) ||
                !EqUserAnns(x.m_UserAnnotations, y.m_UserAnnotations) || !EqGenericParams(x.m_Generics, y.m_Generics) ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) || x.m_RefEnum != y.m_RefEnum ||
                x.m_Linear != y.m_Linear || x.m_UnsafeShare != y.m_UnsafeShare ||
                x.m_UnsafeTransfer != y.m_UnsafeTransfer || x.m_UnsafeReloadSafe != y.m_UnsafeReloadSafe ||
                !EqSpan(x.m_Doc, y.m_Doc, "Enum.doc"))
            {
                return Fail("Enumeration mismatch");
            }
            for (size_t j = 0; j < x.m_Variants.size(); ++j)
            {
                const auto& vx = x.m_Variants[j];
                const auto& vy = y.m_Variants[j];
                if (vx.m_Name != vy.m_Name || !EqSpan(vx.m_Span, vy.m_Span, "Variant.span") ||
                    vx.m_Fields.size() != vy.m_Fields.size() || !EqSpan(vx.m_Doc, vy.m_Doc, "v.doc") ||
                    vx.m_Wraps != vy.m_Wraps || !EqTargetPreds(vx.m_TargetConditions, vy.m_TargetConditions) ||
                    vx.m_Inactive != vy.m_Inactive || !EqUserAnns(vx.m_UserAnnotations, vy.m_UserAnnotations) ||
                    !EqOptExpr(vx.m_Discriminant.get(), vy.m_Discriminant.get()) ||
                    vx.m_HasDiscriminant != vy.m_HasDiscriminant || vx.m_DiscriminantValue != vy.m_DiscriminantValue)
                {
                    return Fail("Variant mismatch");
                }
                for (size_t k = 0; k < vx.m_Fields.size(); ++k)
                {
                    if (!EqField(vx.m_Fields[k], vy.m_Fields[k]))
                    {
                        return false;
                    }
                }
            }
        }
        for (size_t i = 0; i < a.m_Globals.size(); ++i)
        {
            const auto& x = a.m_Globals[i];
            const auto& y = b.m_Globals[i];
            if (x.m_Name != y.m_Name || !EqSpan(x.m_Span, y.m_Span, "Global.span") ||
                !EqOptType(x.m_Annotation, y.m_Annotation) ||
                !EqOptExpr(x.m_Initializer.Get(), y.m_Initializer.Get()) || !EqType(x.m_Type, y.m_Type) ||
                x.m_LinkName != y.m_LinkName || !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) ||
                !EqBuiltinAnns(x.m_Annotations, y.m_Annotations) ||
                !EqUserAnns(x.m_UserAnnotations, y.m_UserAnnotations) || x.m_MutableBinding != y.m_MutableBinding ||
                x.m_PublicSymbol != y.m_PublicSymbol || x.m_CExtern != y.m_CExtern || x.m_Dllimport != y.m_Dllimport ||
                x.m_IsStatic != y.m_IsStatic || x.m_PerThread != y.m_PerThread ||
                !EqSpan(x.m_Doc, y.m_Doc, "Global.doc"))
            {
                return Fail("Global mismatch");
            }
        }
        for (size_t i = 0; i < a.m_Interfaces.size(); ++i)
        {
            const auto& x = a.m_Interfaces[i];
            const auto& y = b.m_Interfaces[i];
            if (x.m_Name != y.m_Name || x.m_ModuleName != y.m_ModuleName ||
                !EqSpan(x.m_Span, y.m_Span, "Interface.span") || x.m_PublicSymbol != y.m_PublicSymbol ||
                !EqGenericParams(x.m_Generics, y.m_Generics) || x.m_Parents.size() != y.m_Parents.size() ||
                x.m_Requirements.size() != y.m_Requirements.size() || x.m_Types.size() != y.m_Types.size() ||
                x.m_Constants.size() != y.m_Constants.size() ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) ||
                x.m_UnsafeInterface != y.m_UnsafeInterface || !EqSpan(x.m_Doc, y.m_Doc, "Interface.doc") ||
                !EqBuiltinAnns(x.m_Annotations, y.m_Annotations))
            {
                return Fail("Interface mismatch");
            }
            for (size_t j = 0; j < x.m_Parents.size(); ++j)
            {
                if (!EqType(x.m_Parents[j].m_Type, y.m_Parents[j].m_Type) ||
                    !EqSpan(x.m_Parents[j].m_Span, y.m_Parents[j].m_Span, "Interface.parent.span"))
                {
                    return Fail("Interface.parent mismatch");
                }
            }
            for (size_t j = 0; j < x.m_Requirements.size(); ++j)
            {
                if (!EqFunction(x.m_Requirements[j], y.m_Requirements[j]))
                {
                    return false;
                }
            }
            for (size_t j = 0; j < x.m_Types.size(); ++j)
            {
                const auto& tx = x.m_Types[j];
                const auto& ty = y.m_Types[j];
                if (tx.m_Name != ty.m_Name || !EqOptType(tx.m_Type, ty.m_Type) ||
                    !EqSpan(tx.m_Span, ty.m_Span, "at.span") || tx.m_Ref != ty.m_Ref || tx.m_Head != ty.m_Head ||
                    !EqGenericParams(tx.m_Bound, ty.m_Bound))
                {
                    return Fail("AssociatedType mismatch");
                }
            }
            for (size_t j = 0; j < x.m_Constants.size(); ++j)
            {
                const auto& cx = x.m_Constants[j];
                const auto& cy = y.m_Constants[j];
                if (cx.m_Name != cy.m_Name || !EqType(cx.m_Type, cy.m_Type) ||
                    !EqSpan(cx.m_Span, cy.m_Span, "ac.span") || cx.m_Head != cy.m_Head)
                {
                    return Fail("AssociatedConst mismatch");
                }
            }
        }
        for (size_t i = 0; i < a.m_StdOnly.size(); ++i)
        {
            if (a.m_StdOnly[i].first != b.m_StdOnly[i].first ||
                !EqSpan(a.m_StdOnly[i].second, b.m_StdOnly[i].second, "std_only.span"))
            {
                return Fail("std_only mismatch");
            }
        }
        for (size_t i = 0; i < a.m_PkgOnly.size(); ++i)
        {
            if (a.m_PkgOnly[i].first != b.m_PkgOnly[i].first ||
                !EqSpan(a.m_PkgOnly[i].second, b.m_PkgOnly[i].second, "pkg_only.span"))
            {
                return Fail("pkg_only mismatch");
            }
        }
        for (size_t i = 0; i < a.m_Conformances.size(); ++i)
        {
            const auto& x = a.m_Conformances[i];
            const auto& y = b.m_Conformances[i];
            if (!EqType(x.m_InterfaceType, y.m_InterfaceType) || !EqType(x.m_Target, y.m_Target) ||
                !EqSpan(x.m_Span, y.m_Span, "cd.span") ||
                !EqSpan(x.m_InterfaceSpan, y.m_InterfaceSpan, "cd.interface_span") ||
                !EqSpan(x.m_TargetSpan, y.m_TargetSpan, "cd.target_span") ||
                !EqSpan(x.m_StatementSpan, y.m_StatementSpan, "cd.statement_span") ||
                x.m_UnsafeMarker != y.m_UnsafeMarker || x.m_Negated != y.m_Negated || x.m_Statement != y.m_Statement ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) ||
                !EqGenericParams(x.m_StatementGenerics, y.m_StatementGenerics) || !EqSpan(x.m_Doc, y.m_Doc, "cd.doc") ||
                !EqOptType(x.m_ResolvedTarget, y.m_ResolvedTarget) || x.m_StatementRecord != y.m_StatementRecord ||
                x.m_Owner != y.m_Owner || x.m_OwnerEnumeration != y.m_OwnerEnumeration ||
                x.m_Poisoned != y.m_Poisoned || x.m_DelegateField != y.m_DelegateField ||
                (!x.m_DelegateField.empty() && !EqSpan(x.m_DelegateSpan, y.m_DelegateSpan, "cd.delegate_span")))
            {
                return Fail("ConformanceDecl mismatch");
            }
        }
        for (size_t i = 0; i < a.m_AssociatedDefinitions.size(); ++i)
        {
            const auto& x = a.m_AssociatedDefinitions[i];
            const auto& y = b.m_AssociatedDefinitions[i];
            if (!EqType(x.m_Owner, y.m_Owner) || !EqOptType(x.m_Interface, y.m_Interface) || x.m_Name != y.m_Name ||
                !EqType(x.m_Type, y.m_Type) || !EqSpan(x.m_Span, y.m_Span, "ad.span") ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions) || !EqOptType(x.m_Resolved, y.m_Resolved) ||
                x.m_Statement != y.m_Statement || x.m_Poisoned != y.m_Poisoned)
            {
                return Fail("AssociatedDefinition mismatch");
            }
        }
        for (size_t i = 0; i < a.m_ExplicitOwnerArgs.size(); ++i)
        {
            const auto& x = a.m_ExplicitOwnerArgs[i];
            const auto& y = b.m_ExplicitOwnerArgs[i];
            if (x.m_Owner != y.m_Owner || x.m_Suggestion != y.m_Suggestion || !EqSpan(x.m_Span, y.m_Span, "eo.span") ||
                x.m_Respell != y.m_Respell)
            {
                return Fail("ExplicitOwnerArgs mismatch");
            }
        }
        for (size_t i = 0; i < a.m_StaticAsserts.size(); ++i)
        {
            const auto& x = a.m_StaticAsserts[i];
            const auto& y = b.m_StaticAsserts[i];
            if (!EqOptExpr(x.m_Expr.Get(), y.m_Expr.Get()) || !EqSpan(x.m_Span, y.m_Span, "sa.span") ||
                !EqTargetPreds(x.m_TargetConditions, y.m_TargetConditions))
            {
                return Fail("StaticAssertion mismatch");
            }
        }
        // Verify internal pointer links resolve to identical traversal IDs.
        for (size_t i = 0; i < a.m_Embeds.size(); ++i)
        {
            if (a.m_Embeds[i].m_Start != b.m_Embeds[i].m_Start ||
                (a.m_Embeds[i].m_Node == nullptr) != (b.m_Embeds[i].m_Node == nullptr))
            {
                return Fail("EmbedSite mismatch");
            }
            if (a.m_Embeds[i].m_Node)
            {
                const auto k_Ia = m_ExprA.find(a.m_Embeds[i].m_Node);
                const auto k_Ib = m_ExprB.find(b.m_Embeds[i].m_Node);
                if (k_Ia == m_ExprA.end() || k_Ib == m_ExprB.end() || k_Ia->second != k_Ib->second)
                {
                    return Fail("EmbedSite node ID mismatch");
                }
            }
        }
        for (size_t i = 0; i < a.m_ConditionBlocks.size(); ++i)
        {
            const auto& ca = a.m_ConditionBlocks[i];
            const auto& cb = b.m_ConditionBlocks[i];
            if (ca.m_Start != cb.m_Start || !EqTargetPreds(ca.m_Conditions, cb.m_Conditions) ||
                (ca.m_Block == nullptr) != (cb.m_Block == nullptr) ||
                (ca.m_Match == nullptr) != (cb.m_Match == nullptr) || (ca.m_Arm == nullptr) != (cb.m_Arm == nullptr))
            {
                return Fail("ConditionBlock mismatch");
            }
            if (ca.m_Block)
            {
                const auto k_Ia = m_StmtA.find(ca.m_Block);
                const auto k_Ib = m_StmtB.find(cb.m_Block);
                if (k_Ia == m_StmtA.end() || k_Ib == m_StmtB.end() || k_Ia->second != k_Ib->second)
                {
                    return Fail("ConditionBlock.block ID mismatch");
                }
            }
            if (ca.m_Match)
            {
                const auto k_Ia = m_ExprA.find(ca.m_Match);
                const auto k_Ib = m_ExprB.find(cb.m_Match);
                if (k_Ia == m_ExprA.end() || k_Ib == m_ExprB.end() || k_Ia->second != k_Ib->second)
                {
                    return Fail("ConditionBlock.match ID mismatch");
                }
            }
            if (ca.m_Arm)
            {
                const auto k_Ia = m_ArmA.find(ca.m_Arm);
                const auto k_Ib = m_ArmB.find(cb.m_Arm);
                if (k_Ia == m_ArmA.end() || k_Ib == m_ArmB.end() || k_Ia->second != k_Ib->second)
                {
                    return Fail("ConditionBlock.arm ID mismatch");
                }
            }
        }
        return true;
    }
};

} // namespace

auto ParsedModulesEquivalent(const Module& a, const Module& b, std::string* mismatch) -> bool
{
    EquivChecker checker{mismatch, {}, {}, {}, {}, {}, {}};
    return checker.EqModule(a, b);
}

} // namespace Agni
