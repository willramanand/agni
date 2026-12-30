#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <vector>

#include "cache/snapshot/SyntaxTraits.hpp"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstEncoder::WriteTargetPred(const TargetPredicate& p)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.WriteU8(static_cast<uint8_t>(p.m_Kind));
    m_W.WriteString(p.m_Predicate);
    m_W.WriteString(p.m_Value);
    m_W.WriteSpan(p.m_Span);
    m_W.VecSize(p.m_Children.size());
    for (const auto& c : p.m_Children)
    {
        WriteTargetPred(c);
    }
}

void AstEncoder::WriteTargetPreds(const std::vector<TargetPredicate>& v)
{
    m_W.VecSize(v.size());
    for (const auto& p : v)
    {
        WriteTargetPred(p);
    }
}

void AstEncoder::WriteBuiltinAnn(const BuiltinAnnotation& a)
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
    m_W.VecSize(a.m_MoreTexts.size());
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

void AstEncoder::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v)
{
    m_W.VecSize(v.size());
    for (const auto& a : v)
    {
        WriteBuiltinAnn(a);
    }
}

void AstEncoder::WriteUserAnn(const UserAnnotation& u)
{
    m_W.WriteString(u.m_Path);
    m_W.VecSize(u.m_SegmentSpans.size());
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

void AstEncoder::WriteUserAnns(const std::vector<UserAnnotation>& v)
{
    m_W.VecSize(v.size());
    for (const auto& u : v)
    {
        WriteUserAnn(u);
    }
}

void AstEncoder::WriteTypeArg(const TypeArgument& a)
{
    WriteType(a.m_Type);
    WriteOptExpr(a.m_Value.get());
    m_W.WriteSpan(a.m_Span);
    m_W.WriteBool(a.m_Resolved);
}

void AstEncoder::WriteTypeArgs(const TypeArguments& args)
{
    m_W.VecSize(args.size());
    for (const auto& a : args)
    {
        WriteTypeArg(a);
    }
}

void AstEncoder::WriteType(const Type& t)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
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
        m_W.VecSize(t.m_Params->size());
        for (const auto& p : *t.m_Params)
        {
            WriteType(p);
        }
    }
}

void AstEncoder::WriteOptType(const OptionalType& ot)
{
    m_W.WriteBool(ot.HasValue());
    if (ot)
    {
        WriteType(*ot);
    }
}

void AstEncoder::WriteGenericParam(const GenericParam& g)
{
    const CodecWriter::DepthGuard k_Dg(m_W);
    if (!k_Dg.m_Ok || !m_W.CountNode())
    {
        return;
    }
    m_W.WriteString(g.m_Name);
    m_W.WriteSpan(g.m_Span);
    m_W.VecSize(g.m_Bounds.size());
    for (const auto& b : g.m_Bounds)
    {
        m_W.WriteString(b);
    }
    WriteOptType(g.m_ConstType);
    uint32_t flags = 0;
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
    if (g.m_NoDropBound)
    {
        flags |= (1u << 14u);
    }
    if (g.m_OwnedBound)
    {
        flags |= (1u << 15u);
    }
    if (g.m_FnBoundLending)
    {
        flags |= (1u << 16u);
    }
    m_W.WriteU32(flags);
    WriteOptType(g.m_DefaultType);
    WriteType(g.m_Type);
    m_W.VecSize(g.m_BoundArgs.size());
    for (const auto& ba : g.m_BoundArgs)
    {
        m_W.WriteBool(ba != nullptr);
        if (ba)
        {
            WriteTypeArgs(*ba);
        }
    }
    m_W.VecSize(g.m_InterfaceArgs.size());
    for (const auto& ia : g.m_InterfaceArgs)
    {
        m_W.VecSize(ia.size());
        for (const auto& t : ia)
        {
            WriteType(t);
        }
    }
    WriteOptType(g.m_FnBound);
    WriteOptType(g.m_FnSignature);
    m_W.VecSize(g.m_Projections.size());
    for (const auto& proj : g.m_Projections)
    {
        WriteGenericParam(proj);
    }
}

void AstEncoder::WriteGenericParams(const std::vector<GenericParam>& gs)
{
    m_W.VecSize(gs.size());
    for (const auto& g : gs)
    {
        WriteGenericParam(g);
    }
}

} // namespace Agni::SyntaxCodecInternal
