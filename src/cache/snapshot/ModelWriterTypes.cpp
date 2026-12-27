#include "cache/snapshot/ModelWriter.hpp"

#include <cstdint>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"

namespace Agni::SnapshotInternal
{

void AstWriter::WriteTargetPred(const TargetPredicate& p)
{
    m_W.WriteU8(static_cast<uint8_t>(p.m_Kind));
    m_W.WriteString(p.m_Predicate);
    m_W.WriteString(p.m_Value);
    m_W.WriteSpan(p.m_Span);
    m_W.WriteVarUint(p.m_Children.size());
    for (const auto& c : p.m_Children)
    {
        WriteTargetPred(c);
    }
}

void AstWriter::WriteTargetPreds(const std::vector<TargetPredicate>& v)
{
    m_W.WriteVarUint(v.size());
    for (const auto& p : v)
    {
        WriteTargetPred(p);
    }
}

void AstWriter::WriteBuiltinAnn(const BuiltinAnnotation& a)
{
    m_W.WriteString(a.m_Space);
    m_W.WriteString(a.m_Name);
    m_W.WriteBool(a.m_Number.has_value());
    if (a.m_Number)
    {
        m_W.WriteVarUint(*a.m_Number);
    }
    m_W.WriteBool(a.m_Text.has_value());
    if (a.m_Text)
    {
        m_W.WriteString(*a.m_Text);
    }
    m_W.WriteSpan(a.m_Span);
    m_W.WriteVarUint(a.m_MoreTexts.size());
    for (const auto& mt : a.m_MoreTexts)
    {
        m_W.WriteString(mt);
    }
    m_W.WriteBool(a.m_Constant.has_value());
    if (a.m_Constant)
    {
        m_W.WriteString(*a.m_Constant);
    }
    m_W.WriteSpan(a.m_ConstantSpan);
}

void AstWriter::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v)
{
    m_W.WriteVarUint(v.size());
    for (const auto& a : v)
    {
        WriteBuiltinAnn(a);
    }
}

void AstWriter::WriteUserAnn(const UserAnnotation& u)
{
    m_W.WriteString(u.m_Path);
    m_W.WriteVarUint(u.m_SegmentSpans.size());
    for (const auto& s : u.m_SegmentSpans)
    {
        m_W.WriteSpan(s);
    }
    m_W.WriteSpan(u.m_PathSpan);
    m_W.WriteSpan(u.m_Span);
    WriteOptExpr(u.m_Init.get());
    m_W.WriteString(u.m_ResolvedStruct);
    m_W.WriteString(u.m_CanonicalValue);
    m_W.WriteString(u.m_DisplayValue);
    WriteOptExpr(u.m_Evaluated.get());
}

void AstWriter::WriteUserAnns(const std::vector<UserAnnotation>& v)
{
    m_W.WriteVarUint(v.size());
    for (const auto& u : v)
    {
        WriteUserAnn(u);
    }
}

void AstWriter::WriteTypeArg(const TypeArgument& a)
{
    WriteType(a.m_Type);
    WriteOptExpr(a.m_Value.get());
    m_W.WriteSpan(a.m_Span);
    m_W.WriteBool(a.m_Resolved);
}

void AstWriter::WriteTypeArgs(const TypeArguments& args)
{
    m_W.WriteVarUint(args.size());
    for (const auto& a : args)
    {
        WriteTypeArg(a);
    }
}

void AstWriter::WriteType(const Type& t)
{
    uint16_t flags = static_cast<uint16_t>(t.m_Form) & 0x0Fu;
    if (t.m_SelfSpelled)
    {
        flags |= (1u << 4u);
    }
    if (t.m_Length != 0)
    {
        flags |= (1u << 5u);
    }
    if (!t.m_LengthText.Empty())
    {
        flags |= (1u << 6u);
    }
    if (!t.m_Spelling.Empty())
    {
        flags |= (1u << 7u);
    }
    if (t.m_LengthExpr)
    {
        flags |= (1u << 8u);
    }
    if (t.m_Element)
    {
        flags |= (1u << 9u);
    }
    if (t.m_Error)
    {
        flags |= (1u << 10u);
    }
    if (t.m_Traits)
    {
        flags |= (1u << 11u);
    }
    if (t.m_Args)
    {
        flags |= (1u << 12u);
    }
    if (t.m_Params)
    {
        flags |= (1u << 13u);
    }
    if (!t.m_ParameterScope.Empty())
    {
        flags |= (1u << 14u);
    }
    if (t.m_ShareQualified)
    {
        flags |= (1u << 15u);
    }
    m_W.WriteU16(flags);
    m_W.WriteString(t.m_Name.Str());
    if (!t.m_ParameterScope.Empty())
    {
        m_W.WriteString(t.m_ParameterScope);
    }
    if (t.m_Length != 0)
    {
        m_W.WriteVarUint(t.m_Length);
    }
    if (!t.m_LengthText.Empty())
    {
        m_W.WriteString(t.m_LengthText);
    }
    if (!t.m_Spelling.Empty())
    {
        m_W.WriteString(t.m_Spelling);
    }
    if (t.m_LengthExpr)
    {
        WriteExpr(*t.m_LengthExpr);
    }
    if (t.m_Element)
    {
        WriteType(*t.m_Element);
    }
    if (t.m_Error)
    {
        WriteType(*t.m_Error);
    }
    if (t.m_Traits)
    {
        m_W.WriteVarUint(PackTraits(*t.m_Traits));
    }
    if (t.m_Args)
    {
        WriteTypeArgs(*t.m_Args);
    }
    if (t.m_Params)
    {
        m_W.WriteVarUint(t.m_Params->size());
        for (const auto& p : *t.m_Params)
        {
            WriteType(p);
        }
    }
}

void AstWriter::WriteOptType(const OptionalType& ot)
{
    m_W.WriteBool(ot.HasValue());
    if (ot)
    {
        WriteType(*ot);
    }
}

void AstWriter::WriteGenericParam(const GenericParam& g)
{
    m_W.WriteString(g.m_Name);
    m_W.WriteSpan(g.m_Span);
    m_W.WriteVarUint(g.m_Bounds.size());
    for (const auto& b : g.m_Bounds)
    {
        m_W.WriteString(b);
    }
    WriteOptType(g.m_ConstType);
    WriteOptType(g.m_DefaultType);
    WriteType(g.m_Type);
    m_W.WriteVarUint(g.m_Interfaces.size());
    for (const auto& [k_U, k_Iface] : g.m_Interfaces)
    {
        (void)k_U;
        WriteIfaceRef(k_Iface);
    }
    uint16_t flags = 0;
    if (g.m_Linear)
    {
        flags |= (1u << 0u);
    }
    if (g.m_Ref)
    {
        flags |= (1u << 1u);
    }
    if (g.m_CopyBound)
    {
        flags |= (1u << 2u);
    }
    if (g.m_LinearBound)
    {
        flags |= (1u << 3u);
    }
    if (g.m_PlainBound)
    {
        flags |= (1u << 4u);
    }
    if (g.m_ShareBound)
    {
        flags |= (1u << 5u);
    }
    if (g.m_TransferBound)
    {
        flags |= (1u << 6u);
    }
    if (g.m_ReloadSafeBound)
    {
        flags |= (1u << 7u);
    }
    if (g.m_RecordBound)
    {
        flags |= (1u << 8u);
    }
    if (g.m_EnumBound)
    {
        flags |= (1u << 9u);
    }
    if (g.m_FnBoundMutable)
    {
        flags |= (1u << 10u);
    }
    if (g.m_FnBoundOnce)
    {
        flags |= (1u << 11u);
    }
    if (g.m_RequiresResultFree)
    {
        flags |= (1u << 12u);
    }
    if (g.m_RequiresSharedBorrows)
    {
        flags |= (1u << 13u);
    }
    if (g.m_RequiresValue)
    {
        flags |= (1u << 14u);
    }
    if (g.m_FnBoundLending)
    {
        flags |= (1u << 15u);
    }
    m_W.WriteU16(flags);
    if (g.m_RequiresValue)
    {
        WriteUnitRef(g.m_RequiresValue->m_Unit);
        m_W.WriteSpan(g.m_RequiresValue->m_Span);
        m_W.WriteU8(std::to_underlying(g.m_RequiresValue->m_Kind));
    }
    m_W.WriteVarUint(g.m_BoundArgs.size());
    for (const auto& ba : g.m_BoundArgs)
    {
        m_W.WriteBool(ba != nullptr);
        if (ba)
        {
            WriteTypeArgs(*ba);
        }
    }
    m_W.WriteVarUint(g.m_InterfaceArgs.size());
    for (const auto& ia : g.m_InterfaceArgs)
    {
        m_W.WriteVarUint(ia.size());
        for (const auto& t : ia)
        {
            WriteType(t);
        }
    }
    WriteOptType(g.m_FnBound);
    WriteOptType(g.m_FnSignature);
    m_W.WriteVarUint(g.m_ResultMembers.size());
    for (const auto& member : g.m_ResultMembers)
    {
        m_W.WriteString(member.m_Name);
        // A new ref tag keeps v10's ordinary edges unchanged. Older
        // readers reject unknown tags before decoding a target.
        if (member.m_Wrapper)
        {
            m_W.WriteU8(4);
        }
        WriteFnRef(member.m_Target);
        if (member.m_Target)
        {
            m_W.WriteVarUint(member.m_Parameter);
            if (member.m_Wrapper)
            {
                WriteType(*member.m_Wrapper);
            }
        }
    }
    m_W.WriteVarUint(g.m_Projections.size());
    for (const auto& proj : g.m_Projections)
    {
        WriteGenericParam(proj);
    }
}

void AstWriter::WriteGenericParams(const std::vector<GenericParam>& v)
{
    m_W.WriteVarUint(v.size());
    for (const auto& g : v)
    {
        WriteGenericParam(g);
    }
}

void AstWriter::WriteStorePlan(const StorePlan& sp)
{
    m_W.WriteBool(sp != nullptr);
    if (!sp)
    {
        return;
    }
    m_W.WriteVarUint(sp->size());
    for (const auto& si : *sp)
    {
        m_W.WriteVarUint(si.m_Dest);
        uint8_t flags = 0;
        if (si.m_Exact)
        {
            flags |= 1u;
        }
        if (si.m_Whole)
        {
            flags |= 2u;
        }
        if (si.m_Opaque)
        {
            flags |= 4u;
        }
        m_W.WriteU8(flags);
        m_W.WriteVarUint(si.m_Sources.size());
        for (const auto& src : si.m_Sources)
        {
            m_W.WriteVarUint(src.m_Index);
            m_W.WriteU8(static_cast<uint8_t>(src.m_Kind));
        }
    }
}

void AstWriter::WriteInstanceCall(const InstanceCall& ic)
{
    WriteFnRef(ic.m_Generic);
    m_W.WriteVarUint(ic.m_Args.size());
    for (const auto& a : ic.m_Args)
    {
        WriteType(a);
    }
}

} // namespace Agni::SnapshotInternal
