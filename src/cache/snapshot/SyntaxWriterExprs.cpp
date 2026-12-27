#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "model/Ast.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstEncoder::WriteOptExpr(const Expr* e)
{
    m_W.WriteBool(e != nullptr);
    if (e)
    {
        WriteExpr(*e);
    }
}

void AstEncoder::WriteOptStmt(const Stmt* s)
{
    m_W.WriteBool(s != nullptr);
    if (s)
    {
        WriteStmt(*s);
    }
}

void AstEncoder::WriteMatchPattern(const MatchPattern& p)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.WriteU8(static_cast<uint8_t>(p.m_Kind));
    m_W.WriteSpan(p.m_Span);
    m_W.WriteString(p.m_Name);
    WriteOptType(p.m_StructType);
    m_W.VecSize(p.m_Entries.size());
    for (const auto& e : p.m_Entries)
    {
        m_W.WriteString(e.m_Key);
        m_W.WriteSpan(e.m_Span);
        m_W.WriteBool(e.m_Sub != nullptr);
        if (e.m_Sub)
        {
            WriteMatchPattern(*e.m_Sub);
        }
    }
    m_W.VecSize(p.m_Values.size());
    for (const auto& vp : p.m_Values)
    {
        WriteOptExpr(vp.m_Low.Get());
        WriteOptExpr(vp.m_High.Get());
        m_W.WriteSpan(vp.m_Span);
        m_W.WriteBool(vp.m_Exclusive);
    }
    m_W.WriteBool(p.m_BoolVal);
    m_W.WriteVarUint(p.m_Arity);
    m_W.WriteBool(p.m_Rest);
}

void AstEncoder::WriteMatchArm(const MatchArm& arm)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.RegisterArm(&arm);
    m_W.WriteSpan(arm.m_Span);
    m_W.WriteString(arm.m_Variant);
    m_W.VecSize(arm.m_Fields.size());
    for (const auto& s : arm.m_Fields)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(arm.m_Bindings.size());
    for (const auto& s : arm.m_Bindings)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(arm.m_FieldIndices.size());
    for (const size_t k_X : arm.m_FieldIndices)
    {
        m_W.WriteVarUint(k_X);
    }
    m_W.VecSize(arm.m_Symbols.size());
    for (const int k_X : arm.m_Symbols)
    {
        m_W.WriteVarInt(k_X);
    }
    m_W.VecSize(arm.m_Types.size());
    for (const auto& t : arm.m_Types)
    {
        WriteType(t);
    }
    m_W.WriteVarUint(arm.m_VariantIndex);
    uint8_t flags = 0;
    if (arm.m_Wildcard)
    {
        flags |= (1u << 0u);
    }
    if (arm.m_Terminates)
    {
        flags |= (1u << 1u);
    }
    if (arm.m_Positional)
    {
        flags |= (1u << 2u);
    }
    if (arm.m_IsStructPattern)
    {
        flags |= (1u << 3u);
    }
    m_W.WriteU8(flags);
    m_W.VecSize(arm.m_Values.size());
    for (const auto& vp : arm.m_Values)
    {
        WriteOptExpr(vp.m_Low.Get());
        WriteOptExpr(vp.m_High.Get());
        m_W.WriteSpan(vp.m_Span);
        m_W.WriteBool(vp.m_Exclusive);
    }
    m_W.WriteBool(arm.m_Pattern != nullptr);
    if (arm.m_Pattern)
    {
        WriteMatchPattern(*arm.m_Pattern);
    }
    m_W.VecSize(arm.m_PayloadPatterns.size());
    for (const auto& pp : arm.m_PayloadPatterns)
    {
        m_W.WriteBool(pp != nullptr);
        if (pp)
        {
            WriteMatchPattern(*pp);
        }
    }
    m_W.WriteVarUint(arm.m_OrGroup);
    m_W.VecSize(arm.m_Alternatives.size());
    for (const auto& alt : arm.m_Alternatives)
    {
        m_W.WriteSpan(alt.m_Span);
        m_W.WriteString(alt.m_Variant);
        m_W.VecSize(alt.m_Fields.size());
        for (const auto& f : alt.m_Fields)
        {
            m_W.WriteString(f);
        }
        m_W.VecSize(alt.m_Bindings.size());
        for (const auto& b : alt.m_Bindings)
        {
            m_W.WriteString(b);
        }
        m_W.VecSize(alt.m_PayloadPatterns.size());
        for (const auto& pp : alt.m_PayloadPatterns)
        {
            m_W.WriteBool(pp != nullptr);
            if (pp)
            {
                WriteMatchPattern(*pp);
            }
        }
        m_W.WriteBool(alt.m_Positional);
    }
    WriteOptExpr(arm.m_Guard.Get());
    WriteOptExpr(arm.m_Expr.Get());
    WriteOptStmt(arm.m_Body.Get());
    WriteTargetPreds(arm.m_TargetConditions);
}

void AstEncoder::WriteExpr(const Expr& e)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.RegisterExpr(&e);
    m_W.WriteU8(static_cast<uint8_t>(e.m_Kind));
    m_W.WriteU8(static_cast<uint8_t>(e.m_Literal));
    m_W.WriteSpan(e.m_Span);
    m_W.WriteString(e.m_Text);
    uint32_t flags = 0;
    const auto k_SetBit = [&](unsigned bit, bool v)
    {
        if (v)
        {
            flags |= (uint32_t{1} << bit);
        }
    };
    k_SetBit(0, e.m_Parenthesized);
    k_SetBit(1, e.m_RawValueRead);
    k_SetBit(2, e.m_RangeIndex);
    k_SetBit(3, e.m_RestDefaults);
    k_SetBit(4, e.m_TypeArgsOnType);
    k_SetBit(5, e.m_SelfSpelled);
    k_SetBit(6, e.m_ParamsPack);
    k_SetBit(7, e.m_BorrowCarried);
    k_SetBit(8, e.m_IsPlace);
    k_SetBit(9, e.m_MutablePlace);
    k_SetBit(11, e.m_RedundantCast);
    k_SetBit(12, e.m_UnionMember);
    k_SetBit(13, e.m_Terminates);
    k_SetBit(14, e.m_StatementMatch);
    k_SetBit(15, e.m_OperandsFirst);
    k_SetBit(16, e.m_FreshLoan);
    k_SetBit(17, e.m_CarriedView);
    k_SetBit(18, e.m_StoreResult);
    k_SetBit(19, e.m_MovesOpaqueInputs);
    k_SetBit(20, e.m_ScopedSpawn);
    k_SetBit(21, e.m_Interpolation);
    k_SetBit(22, e.m_Prechecked);
    k_SetBit(23, e.m_ResultConstructor);
    k_SetBit(24, e.m_LayoutQuery);
    k_SetBit(25, e.m_EmbedPending);
    k_SetBit(26, e.m_Autoref);
    k_SetBit(27, e.m_TypeLevelPath);
    k_SetBit(28, e.m_ContextualCall);
    k_SetBit(29, e.m_FieldShorthand);
    k_SetBit(30, e.m_UpdateBase != nullptr);
    m_W.WriteU32(flags);

    uint16_t ext = 0;
    if (!e.m_Args.empty())
    {
        ext |= (1u << 0u);
    }
    if (!e.m_Arms.empty())
    {
        ext |= (1u << 1u);
    }
    if (e.m_Count)
    {
        ext |= (1u << 2u);
    }
    if (e.m_CastType.Present())
    {
        ext |= (1u << 3u);
    }
    if (e.m_Constant)
    {
        ext |= (1u << 4u);
    }
    if (e.m_FloatingConstant)
    {
        ext |= (1u << 5u);
    }
    if (e.m_Symbol != -1 || e.m_DynSlot != -1 || e.m_Wrap != -1)
    {
        ext |= (1u << 6u);
    }
    if (!e.m_LinkName.Empty())
    {
        ext |= (1u << 7u);
    }
    if (e.m_TypeArgs)
    {
        ext |= (1u << 8u);
    }
    if (e.m_BoundArguments)
    {
        ext |= (1u << 9u);
    }
    if (e.m_BorrowSource || !e.m_BorrowField.empty() || e.m_BorrowSourcesMore)
    {
        ext |= (1u << 10u);
    }
    if (e.m_PackedAlign != 0 || e.m_BitWidth != 0 || e.m_TreeDepth != 1 || e.m_ModuleSegments != 0)
    {
        ext |= (1u << 11u);
    }
    if (!e.m_FieldNames.empty() || !e.m_FieldIndices.empty())
    {
        ext |= (1u << 12u);
    }
    if (e.m_OwnerTypeArgs)
    {
        ext |= (1u << 13u);
    }
    if (e.m_SynthesizedDefaults != 0)
    {
        ext |= (1u << 14u);
    }
    m_W.WriteU16(ext);
    WriteType(e.m_Type);

    if (ext & (1u << 0u))
    {
        m_W.VecSize(e.m_Args.size());
        for (const auto& a : e.m_Args)
        {
            WriteOptExpr(a.Get());
        }
    }
    if (ext & (1u << 1u))
    {
        m_W.VecSize(e.m_Arms.size());
        for (const auto& arm : e.m_Arms)
        {
            m_W.WriteBool(arm != nullptr);
            if (arm)
            {
                WriteMatchArm(*arm);
            }
        }
    }
    if (ext & (1u << 2u))
    {
        WriteExpr(*e.m_Count);
    }
    if (ext & (1u << 3u))
    {
        WriteType(e.m_CastType.Get());
    }
    if (ext & (1u << 4u))
    {
        m_W.WriteWideConst(e.m_Constant);
    }
    if ((ext & (1u << 5u)) != 0u && e.m_FloatingConstant.has_value())
    {
        m_W.WriteF64(*e.m_FloatingConstant);
    }
    if (ext & (1u << 6u))
    {
        m_W.WriteVarInt(e.m_Symbol);
        m_W.WriteVarInt(e.m_DynSlot);
        m_W.WriteVarInt(e.m_Wrap);
    }
    if (ext & (1u << 7u))
    {
        m_W.WriteString(e.m_LinkName);
    }
    if (ext & (1u << 8u))
    {
        WriteTypeArgs(*e.m_TypeArgs);
    }
    if (ext & (1u << 9u))
    {
        m_W.VecSize(e.m_BoundArguments->size());
        for (const auto& t : *e.m_BoundArguments)
        {
            WriteType(t);
        }
    }
    if (ext & (1u << 10u))
    {
        m_W.WriteBool(e.m_BorrowSource.has_value());
        if (e.m_BorrowSource)
        {
            m_W.WriteVarUint(*e.m_BorrowSource);
        }
        m_W.VecSize(e.m_BorrowField.size());
        for (const size_t k_Idx : e.m_BorrowField)
        {
            m_W.WriteVarUint(k_Idx);
        }
        m_W.WriteBool(e.m_BorrowSourcesMore != nullptr);
        if (e.m_BorrowSourcesMore)
        {
            m_W.VecSize(e.m_BorrowSourcesMore->size());
            for (const size_t k_Idx : *e.m_BorrowSourcesMore)
            {
                m_W.WriteVarUint(k_Idx);
            }
        }
    }
    if (ext & (1u << 11u))
    {
        m_W.WriteVarUint(e.m_PackedAlign);
        m_W.WriteVarUint(e.m_BitWidth);
        m_W.WriteVarUint(e.m_TreeDepth);
        m_W.WriteVarUint(e.m_ModuleSegments);
    }
    if (ext & (1u << 12u))
    {
        m_W.VecSize(e.m_FieldNames.size());
        for (const auto& fn : e.m_FieldNames)
        {
            m_W.WriteString(fn);
        }
        m_W.VecSize(e.m_FieldIndices.size());
        for (const size_t k_Fi : e.m_FieldIndices)
        {
            m_W.WriteVarUint(k_Fi);
        }
    }
    if (ext & (1u << 13u))
    {
        WriteTypeArgs(*e.m_OwnerTypeArgs);
    }
    if (ext & (1u << 14u))
    {
        m_W.WriteU8(e.m_SynthesizedDefaults);
    }
    if (e.m_UpdateBase != nullptr)
    {
        WriteExpr(*e.m_UpdateBase);
        m_W.WriteSpan(e.m_UpdateBaseSpan);
    }
}

void AstEncoder::WriteStmt(const Stmt& s)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.RegisterStmt(&s);
    m_W.WriteU8(static_cast<uint8_t>(s.m_Kind));
    uint16_t flags = 0;
    if (s.m_MutableBinding)
    {
        flags |= (1u << 0u);
    }
    if (s.m_ValueFirst)
    {
        flags |= (1u << 1u);
    }
    if (s.m_UnsafeBlock)
    {
        flags |= (1u << 2u);
    }
    if (s.m_IfLetPattern)
    {
        flags |= (1u << 3u);
    }
    if (s.m_RangeFor)
    {
        flags |= (1u << 4u);
    }
    if (s.m_ForIn)
    {
        flags |= (1u << 5u);
    }
    if (s.m_ForExclusive)
    {
        flags |= (1u << 6u);
    }
    if (s.m_ForEnumerate)
    {
        flags |= (1u << 7u);
    }
    if (s.m_DestructurePart)
    {
        flags |= (1u << 8u);
    }
    if (s.m_DestructureEnd)
    {
        flags |= (1u << 9u);
    }
    if (s.m_Destructure)
    {
        flags |= (1u << 10u);
    }
    if (s.m_ConstFor)
    {
        flags |= (1u << 11u);
    }
    if (s.m_Annotation)
    {
        flags |= (1u << 12u);
    }
    if (!s.m_Op.Empty() || !s.m_Label.Empty())
    {
        flags |= (1u << 13u);
    }
    if (s.m_AsyncLet)
    {
        flags |= (1u << 14u);
    }
    if (s.m_ConsumeSelf)
    {
        flags |= (1u << 15u);
    }
    m_W.WriteU16(flags);
    m_W.WriteSpan(s.m_Span);
    m_W.WriteVarInt(s.m_Symbol);
    m_W.WriteVarInt(s.m_LoopDepth);
    m_W.WriteString(s.m_Name);
    if (flags & (1u << 13u))
    {
        m_W.WriteString(s.m_Op);
        m_W.WriteString(s.m_Label);
    }
    if (s.m_Destructure)
    {
        const auto& d = *s.m_Destructure;
        WriteType(d.m_Type);
        m_W.VecSize(d.m_Fields.size());
        for (const auto& x : d.m_Fields)
        {
            m_W.WriteString(x);
        }
        m_W.VecSize(d.m_Names.size());
        for (const auto& x : d.m_Names)
        {
            m_W.WriteString(x);
        }
        m_W.VecSize(d.m_Spans.size());
        for (const auto& x : d.m_Spans)
        {
            m_W.WriteSpan(x);
        }
        m_W.VecSize(d.m_Indices.size());
        for (const size_t k_X : d.m_Indices)
        {
            m_W.WriteVarUint(k_X);
        }
        m_W.WriteVarUint(d.m_Arity);
        m_W.WriteBool(d.m_Rest);
        m_W.WriteBool(d.m_Tuple);
        m_W.WriteBool(d.m_AllowRef);
    }
    if (s.m_ConstFor)
    {
        const auto& cf = *s.m_ConstFor;
        m_W.WriteU8(static_cast<uint8_t>(cf.m_Kind));
        m_W.WriteString(cf.m_VarName);
        m_W.WriteSpan(cf.m_VarSpan);
        m_W.WriteString(cf.m_ParamName);
        WriteGenericParams(cf.m_Bounds);
        m_W.VecSize(cf.m_PrefixTypes.size());
        for (const auto& pt : cf.m_PrefixTypes)
        {
            WriteType(pt);
        }
        WriteType(cf.m_TargetType);
        WriteType(cf.m_FieldType);
        m_W.WriteVarInt(cf.m_ParentVariantSymbol);
    }
    if (s.m_Annotation)
    {
        WriteType(*s.m_Annotation);
    }
    WriteType(s.m_Type);
    WriteOptExpr(s.m_Expr.Get());
    WriteOptExpr(s.m_Condition.Get());
    WriteOptExpr(s.m_Place.Get());
    m_W.VecSize(s.m_Statements.size());
    for (const auto& st : s.m_Statements)
    {
        WriteOptStmt(st.Get());
    }
    WriteOptStmt(s.m_Body.Get());
    WriteOptStmt(s.m_Otherwise.Get());
    WriteOptStmt(s.m_Init.Get());
    WriteOptStmt(s.m_Increment.Get());
}

} // namespace Agni::SyntaxCodecInternal
