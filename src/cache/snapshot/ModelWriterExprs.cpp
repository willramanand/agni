#include "cache/snapshot/ModelWriter.hpp"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/Binary.hpp"
#include "model/Ast.hpp"

namespace Agni::SnapshotInternal
{

void AstWriter::WriteOptExpr(const Expr* e)
{
    m_W.WriteBool(e != nullptr);
    if (e)
    {
        WriteExpr(*e);
    }
}

void AstWriter::WriteMatchValuePattern(const MatchValuePattern& vp)
{
    WriteOptExpr(vp.m_Low.Get());
    WriteOptExpr(vp.m_High.Get());
    m_W.WriteSpan(vp.m_Span);
    m_W.WriteBool(vp.m_Exclusive);
}

void AstWriter::WriteMatchPattern(const MatchPattern& mp)
{
    m_W.WriteU8(static_cast<uint8_t>(mp.m_Kind));
    m_W.WriteSpan(mp.m_Span);
    m_W.WriteString(mp.m_Name);
    WriteOptType(mp.m_StructType);
    m_W.WriteVarUint(mp.m_Entries.size());
    for (const auto& e : mp.m_Entries)
    {
        m_W.WriteString(e.m_Key);
        m_W.WriteSpan(e.m_Span);
        m_W.WriteBool(e.m_Sub != nullptr);
        if (e.m_Sub)
        {
            WriteMatchPattern(*e.m_Sub);
        }
    }
    m_W.WriteVarUint(mp.m_Values.size());
    for (const auto& v : mp.m_Values)
    {
        WriteMatchValuePattern(v);
    }
    m_W.WriteBool(mp.m_BoolVal);
    m_W.WriteVarUint(mp.m_Arity);
    m_W.WriteBool(mp.m_Rest);
}

void AstWriter::WriteMatchArm(const MatchArm& arm)
{
    m_W.WriteSpan(arm.m_Span);
    m_W.WriteString(arm.m_Variant);
    m_W.WriteVarUint(arm.m_Fields.size());
    for (const auto& s : arm.m_Fields)
    {
        m_W.WriteString(s);
    }
    m_W.WriteVarUint(arm.m_Bindings.size());
    for (const auto& s : arm.m_Bindings)
    {
        m_W.WriteString(s);
    }
    m_W.WriteVarUint(arm.m_FieldIndices.size());
    for (const size_t k_Idx : arm.m_FieldIndices)
    {
        m_W.WriteVarUint(k_Idx);
    }
    m_W.WriteVarUint(arm.m_Symbols.size());
    for (const int k_Sym : arm.m_Symbols)
    {
        m_W.LocalSym(k_Sym);
    }
    m_W.WriteVarUint(arm.m_Types.size());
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
    m_W.WriteVarUint(arm.m_Values.size());
    for (const auto& vp : arm.m_Values)
    {
        WriteMatchValuePattern(vp);
    }
    m_W.WriteBool(arm.m_Pattern != nullptr);
    if (arm.m_Pattern)
    {
        WriteMatchPattern(*arm.m_Pattern);
    }
    m_W.WriteVarUint(arm.m_PayloadPatterns.size());
    for (const auto& pp : arm.m_PayloadPatterns)
    {
        m_W.WriteBool(pp != nullptr);
        if (pp)
        {
            WriteMatchPattern(*pp);
        }
    }
    m_W.WriteVarUint(arm.m_OrGroup);
    m_W.WriteVarUint(arm.m_Alternatives.size());
    for (const auto& alt : arm.m_Alternatives)
    {
        m_W.WriteSpan(alt.m_Span);
        m_W.WriteString(alt.m_Variant);
        m_W.WriteVarUint(alt.m_Fields.size());
        for (const auto& f : alt.m_Fields)
        {
            m_W.WriteString(f);
        }
        m_W.WriteVarUint(alt.m_Bindings.size());
        for (const auto& b : alt.m_Bindings)
        {
            m_W.WriteString(b);
        }
        m_W.WriteVarUint(alt.m_PayloadPatterns.size());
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
    m_W.WriteVarUint(arm.m_FieldPaths.size());
    for (const auto& fp : arm.m_FieldPaths)
    {
        m_W.WriteVarUint(fp.size());
        for (const size_t k_Step : fp)
        {
            m_W.WriteVarUint(k_Step);
        }
    }
    m_W.WriteVarUint(arm.m_FieldTests.size());
    for (const auto& ft : arm.m_FieldTests)
    {
        m_W.WriteVarUint(ft.m_Path.size());
        for (const size_t k_Step : ft.m_Path)
        {
            m_W.WriteVarUint(k_Step);
        }
        m_W.WriteVarUint(ft.m_Ranges.size());
        for (const auto& r : ft.m_Ranges)
        {
            m_W.WriteWide(r.m_Low);
            m_W.WriteWide(r.m_High);
        }
        WriteType(ft.m_Type);
        m_W.WriteBool(ft.m_IsBool);
        m_W.WriteBool(ft.m_BoolVal);
        m_W.WriteSpan(ft.m_Span);
        m_W.WriteBool(ft.m_IsTag);
        m_W.WriteVarUint(ft.m_Tag);
    }
    m_W.WriteVarUint(arm.m_DropPaths.size());
    for (const auto& [k_Dp, k_Dt] : arm.m_DropPaths)
    {
        m_W.WriteVarUint(k_Dp.size());
        for (const size_t k_Step : k_Dp)
        {
            m_W.WriteVarUint(k_Step);
        }
        WriteType(k_Dt);
    }
    WriteOptExpr(arm.m_Guard.Get());
    WriteOptExpr(arm.m_Expr.Get());
    WriteOptStmt(arm.m_Body.Get());
    WriteTargetPreds(arm.m_TargetConditions);
}

void AstWriter::WriteExpr(const Expr& e)
{
    m_W.WriteU8(static_cast<uint8_t>(e.m_Kind));
    m_W.WriteU8(static_cast<uint8_t>(e.m_Literal));
    m_W.WriteSpan(e.m_Span);
    m_W.WriteString(e.m_Text);
    uint32_t flags = 0;
    if (e.m_Parenthesized)
    {
        flags |= (1u << 0u);
    }
    if (e.m_RawValueRead)
    {
        flags |= (1u << 1u);
    }
    if (e.m_RangeIndex)
    {
        flags |= (1u << 2u);
    }
    if (e.m_RestDefaults)
    {
        flags |= (1u << 3u);
    }
    if (e.m_TypeArgsOnType)
    {
        flags |= (1u << 4u);
    }
    if (e.m_SelfSpelled)
    {
        flags |= (1u << 5u);
    }
    if (e.m_ParamsPack)
    {
        flags |= (1u << 6u);
    }
    if (e.m_BorrowCarried)
    {
        flags |= (1u << 7u);
    }
    if (e.m_IsPlace)
    {
        flags |= (1u << 8u);
    }
    if (e.m_MutablePlace)
    {
        flags |= (1u << 9u);
    }
    if (e.m_RedundantCast)
    {
        flags |= (1u << 11u);
    }
    if (e.m_UnionMember)
    {
        flags |= (1u << 12u);
    }
    if (e.m_Terminates)
    {
        flags |= (1u << 13u);
    }
    if (e.m_StatementMatch)
    {
        flags |= (1u << 14u);
    }
    if (e.m_OperandsFirst)
    {
        flags |= (1u << 15u);
    }
    if (e.m_FreshLoan)
    {
        flags |= (1u << 16u);
    }
    if (e.m_CarriedView)
    {
        flags |= (1u << 17u);
    }
    if (e.m_StoreResult)
    {
        flags |= (1u << 18u);
    }
    if (e.m_ScopedSpawn)
    {
        flags |= (1u << 19u);
    }
    if (e.m_Interpolation)
    {
        flags |= (1u << 20u);
    }
    if (e.m_Prechecked)
    {
        flags |= (1u << 21u);
    }
    if (e.m_ResultConstructor)
    {
        flags |= (1u << 22u);
    }
    if (e.m_LayoutQuery)
    {
        flags |= (1u << 23u);
    }
    if (e.m_EmbedPending)
    {
        flags |= (1u << 24u);
    }
    if (e.m_MovesOpaqueInputs)
    {
        flags |= (1u << 25u);
    }
    if (e.m_Autoref)
    {
        flags |= (1u << 26u);
    }
    if (e.m_TypeLevelPath)
    {
        flags |= (1u << 27u);
    }
    if (e.m_ContextualCall)
    {
        flags |= (1u << 28u);
    }
    if (e.m_FieldShorthand)
    {
        flags |= (1u << 29u);
    }
    if (e.m_UpdateBase != nullptr)
    {
        flags |= (1u << 30u);
    }
    // Optional-section presence bits in top bits / second mask to keep common
    // Exprs tiny:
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
    if (e.m_InstanceCall)
    {
        ext |= (1u << 9u);
    }
    if (e.m_BoundInterface || e.m_DynInterface || e.m_DynSlotCalls || e.m_BoundArguments)
    {
        ext |= (1u << 10u);
    }
    if (e.m_BorrowSource || !e.m_BorrowField.empty() || e.m_BorrowSourcesMore || e.m_StoreInto)
    {
        ext |= (1u << 11u);
    }
    if (e.m_PackedAlign != 0 || e.m_BitWidth != 0 || e.m_TreeDepth != 1 || e.m_ModuleSegments != 0)
    {
        ext |= (1u << 12u);
    }
    if (!e.m_FieldNames.empty() || !e.m_FieldIndices.empty())
    {
        ext |= (1u << 13u);
    }
    if (e.m_OwnerTypeArgs)
    {
        ext |= (1u << 14u);
    }
    if (e.m_SynthesizedDefaults != 0)
    {
        ext |= (1u << 15u);
    }
    m_W.WriteVarUint(flags);
    m_W.WriteU16(ext);
    WriteType(e.m_Type);
    if (ext & (1u << 0u))
    {
        m_W.WriteVarUint(e.m_Args.size());
        for (const auto& a : e.m_Args)
        {
            WriteOptExpr(a.Get());
        }
    }
    if (ext & (1u << 1u))
    {
        m_W.WriteVarUint(e.m_Arms.size());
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
        m_W.WriteWide(*e.m_Constant);
    }
    if ((ext & (1u << 5u)) != 0u && e.m_FloatingConstant.has_value())
    {
        m_W.WriteF64(*e.m_FloatingConstant);
    }
    if (ext & (1u << 6u))
    {
        m_W.LocalSym(e.m_Symbol);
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
        WriteInstanceCall(*e.m_InstanceCall);
    }
    if (ext & (1u << 10u))
    {
        WriteIfaceRef(e.m_BoundInterface);
        WriteIfaceRef(e.m_DynInterface);
        m_W.WriteBool(e.m_DynSlotCalls != nullptr);
        if (e.m_DynSlotCalls)
        {
            m_W.WriteVarUint(e.m_DynSlotCalls->size());
            for (const auto& sc : *e.m_DynSlotCalls)
            {
                m_W.WriteBool(sc != nullptr);
                if (sc)
                {
                    WriteInstanceCall(*sc);
                }
            }
        }
        m_W.WriteBool(e.m_BoundArguments != nullptr);
        if (e.m_BoundArguments)
        {
            m_W.WriteVarUint(e.m_BoundArguments->size());
            for (const auto& ba : *e.m_BoundArguments)
            {
                WriteType(ba);
            }
        }
    }
    if (ext & (1u << 11u))
    {
        m_W.WriteBool(e.m_BorrowSource.has_value());
        if (e.m_BorrowSource)
        {
            m_W.WriteVarUint(*e.m_BorrowSource);
        }
        m_W.WriteVarUint(e.m_BorrowField.size());
        for (const size_t k_Bf : e.m_BorrowField)
        {
            m_W.WriteVarUint(k_Bf);
        }
        m_W.WriteBool(e.m_BorrowSourcesMore != nullptr);
        if (e.m_BorrowSourcesMore)
        {
            m_W.WriteVarUint(e.m_BorrowSourcesMore->size());
            for (const size_t k_Bs : *e.m_BorrowSourcesMore)
            {
                m_W.WriteVarUint(k_Bs);
            }
        }
        WriteStorePlan(e.m_StoreInto);
    }
    if (ext & (1u << 12u))
    {
        m_W.WriteVarUint(e.m_PackedAlign);
        m_W.WriteVarUint(e.m_BitWidth);
        m_W.WriteVarUint(e.m_TreeDepth);
        m_W.WriteVarUint(e.m_ModuleSegments);
    }
    if (ext & (1u << 13u))
    {
        m_W.WriteVarUint(e.m_FieldNames.size());
        for (const auto& fn : e.m_FieldNames)
        {
            m_W.WriteString(fn);
        }
        m_W.WriteVarUint(e.m_FieldIndices.size());
        for (const size_t k_Fi : e.m_FieldIndices)
        {
            m_W.WriteVarUint(k_Fi);
        }
    }
    if (ext & (1u << 14u))
    {
        WriteTypeArgs(*e.m_OwnerTypeArgs);
    }
    if (ext & (1u << 15u))
    {
        m_W.WriteU8(e.m_SynthesizedDefaults);
    }
    if (e.m_UpdateBase != nullptr)
    {
        WriteExpr(*e.m_UpdateBase);
        m_W.WriteSpan(e.m_UpdateBaseSpan);
    }
}

void AstWriter::WriteOptStmt(const Stmt* s)
{
    m_W.WriteBool(s != nullptr);
    if (s)
    {
        WriteStmt(*s);
    }
}

void AstWriter::WriteStmt(const Stmt& s)
{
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
    m_W.LocalSym(s.m_Symbol);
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
        m_W.WriteVarUint(d.m_Fields.size());
        for (const auto& x : d.m_Fields)
        {
            m_W.WriteString(x);
        }
        m_W.WriteVarUint(d.m_Names.size());
        for (const auto& x : d.m_Names)
        {
            m_W.WriteString(x);
        }
        m_W.WriteVarUint(d.m_Spans.size());
        for (const auto& x : d.m_Spans)
        {
            m_W.WriteSpan(x);
        }
        m_W.WriteVarUint(d.m_Indices.size());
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
        m_W.WriteVarUint(cf.m_PrefixTypes.size());
        for (const auto& pt : cf.m_PrefixTypes)
        {
            WriteType(pt);
        }
        WriteType(cf.m_TargetType);
        WriteType(cf.m_FieldType);
        m_W.LocalSym(cf.m_ParentVariantSymbol);
    }
    if (s.m_Annotation)
    {
        WriteType(*s.m_Annotation);
    }
    WriteType(s.m_Type);
    WriteOptExpr(s.m_Expr.Get());
    WriteOptExpr(s.m_Condition.Get());
    WriteOptExpr(s.m_Place.Get());
    m_W.WriteVarUint(s.m_Statements.size());
    for (const auto& st : s.m_Statements)
    {
        WriteOptStmt(st.Get());
    }
    WriteOptStmt(s.m_Body.Get());
    WriteOptStmt(s.m_Otherwise.Get());
    WriteOptStmt(s.m_Init.Get());
    WriteOptStmt(s.m_Increment.Get());
}

} // namespace Agni::SnapshotInternal
