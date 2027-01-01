#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "cache/snapshot/SyntaxTraits.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstDecoder::ReadTargetPred(TargetPredicate& p)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    const uint8_t k_KindRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_KindRaw > static_cast<uint8_t>(TargetPredicate::Kind::Not))
    {
        m_R.Fail();
        return;
    }
    p.m_Kind = static_cast<TargetPredicate::Kind>(k_KindRaw);
    p.m_Predicate = m_R.ReadString();
    p.m_Value = m_R.ReadString();
    p.m_Span = m_R.ReadSpan();
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    p.m_Children.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadTargetPred(p.m_Children[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstDecoder::ReadTargetPreds(std::vector<TargetPredicate>& out)
{
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    out.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadTargetPred(out[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstDecoder::ReadBuiltinAnn(BuiltinAnnotation& a)
{
    a.m_Space = m_R.ReadString();
    a.m_Name = m_R.ReadString();
    if (m_R.ReadBool())
    {
        a.m_Number = m_R.ReadVarUint();
    }
    else
    {
        a.m_Number.reset();
    }
    if (m_R.ReadBool())
    {
        a.m_Text = m_R.ReadString();
    }
    else
    {
        a.m_Text.reset();
    }
    a.m_Span = m_R.ReadSpan();
    const size_t k_Mn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    a.m_MoreTexts.resize(k_Mn);
    for (size_t i = 0; i < k_Mn; ++i)
    {
        a.m_MoreTexts[i] = m_R.ReadString();
    }
    if (m_R.ReadBool())
    {
        a.m_Constant = m_R.ReadString();
    }
    else
    {
        a.m_Constant.reset();
    }
    a.m_ConstantSpan = m_R.ReadSpan();
}

void AstDecoder::ReadBuiltinAnns(std::vector<BuiltinAnnotation>& out)
{
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    out.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadBuiltinAnn(out[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

auto AstDecoder::ReadSharedExpr() -> std::shared_ptr<Expr>
{
    const AstArenaPauseGuard k_Pause;
    auto e = std::make_shared<Expr>();
    ReadExpr(*e);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    return e;
}

void AstDecoder::ReadUserAnn(UserAnnotation& u)
{
    u.m_Path = m_R.ReadString();
    const size_t k_Sn = m_R.Count(k_AstCodecMaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    u.m_SegmentSpans.resize(k_Sn);
    for (size_t i = 0; i < k_Sn; ++i)
    {
        u.m_SegmentSpans[i] = m_R.ReadSpan();
    }
    u.m_PathSpan = m_R.ReadSpan();
    u.m_Span = m_R.ReadSpan();
    if (m_R.ReadBool())
    {
        u.m_Init = ReadSharedExpr();
    }
    else
    {
        u.m_Init.reset();
    }
    u.m_ResolvedStruct = m_R.ReadString();
    u.m_CanonicalValue = m_R.ReadString();
    u.m_DisplayValue = m_R.ReadString();
    if (m_R.ReadBool())
    {
        u.m_Evaluated = ReadSharedExpr();
    }
    else
    {
        u.m_Evaluated.reset();
    }
}

void AstDecoder::ReadUserAnns(std::vector<UserAnnotation>& out)
{
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 8);
    if (m_R.m_Failed)
    {
        return;
    }
    out.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadUserAnn(out[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

auto AstDecoder::ReadTypeArgs() -> std::shared_ptr<const TypeArguments>
{
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    auto out = std::make_shared<TypeArguments>(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        auto& a = (*out)[i];
        ReadType(a.m_Type);
        if (m_R.ReadBool())
        {
            a.m_Value = ReadSharedExpr();
        }
        a.m_Span = m_R.ReadSpan();
        a.m_Resolved = m_R.ReadBool();
        if (m_R.m_Failed)
        {
            return nullptr;
        }
    }
    return out;
}

void AstDecoder::ReadType(Type& t)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    const uint16_t k_Flags = m_R.ReadU16();
    if (m_R.m_Failed)
    {
        return;
    }
    const uint8_t k_FormRaw = static_cast<uint8_t>(k_Flags & 0x0Fu);
    if (k_FormRaw > static_cast<uint8_t>(Type::Form::Tuple))
    {
        m_R.Fail();
        return;
    }
    t.m_Form = static_cast<Type::Form>(k_FormRaw);
    t.m_SelfSpelled = (k_Flags & (1u << 4u)) != 0;
    t.m_ShareQualified = (k_Flags & (1u << 15u)) != 0;
    t.m_Name = m_R.ReadTypeName();
    if (k_Flags & (1u << 14u))
    {
        t.m_ParameterScope = m_R.ReadString();
    }
    t.m_Length = (k_Flags & (1u << 5u)) != 0 ? m_R.ReadVarUint() : 0;
    if (k_Flags & (1u << 6u))
    {
        t.m_LengthText = m_R.ReadString();
    }
    if (k_Flags & (1u << 7u))
    {
        t.m_Spelling = m_R.ReadString();
    }
    if (k_Flags & (1u << 8u))
    {
        t.m_LengthExpr = ReadSharedExpr();
    }
    if (k_Flags & (1u << 9u))
    {
        auto el = std::make_shared<Type>();
        ReadType(*el);
        t.m_Element = std::move(el);
    }
    if (k_Flags & (1u << 10u))
    {
        auto er = std::make_shared<Type>();
        ReadType(*er);
        t.m_Error = std::move(er);
    }
    if (k_Flags & (1u << 11u))
    {
        const uint64_t k_Packed = m_R.ReadVarUint();
        constexpr uint64_t k_KnownTraitBits = 0x01FFFFFFULL;
        const uint64_t k_Role = (k_Packed >> 20u) & 0xFULL;
        if (m_R.m_Failed || (k_Packed & ~k_KnownTraitBits) != 0 || k_Role > static_cast<uint64_t>(LiteralRole::WText))
        {
            m_R.Fail();
            return;
        }
        t.m_Traits = std::make_shared<TypeTraits>(UnpackTraits(static_cast<uint32_t>(k_Packed)));
    }
    if (k_Flags & (1u << 12u))
    {
        t.m_Args = ReadTypeArgs();
    }
    if (k_Flags & (1u << 13u))
    {
        const size_t k_Pn = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        auto ps = std::make_shared<std::vector<Type>>(k_Pn);
        for (size_t i = 0; i < k_Pn; ++i)
        {
            ReadType((*ps)[i]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        t.m_Params = std::move(ps);
    }
    if (t.m_ShareQualified && !((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Interface) && !t.m_Params))
    {
        m_R.Fail();
        return;
    }
}

void AstDecoder::ReadOptType(OptionalType& ot)
{
    if (m_R.ReadBool())
    {
        Type t;
        ReadType(t);
        ot = std::move(t);
    }
    else
    {
        ot.Reset();
    }
}

void AstDecoder::ReadGenericParam(GenericParam& g)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    g.m_Name = m_R.ReadString();
    g.m_Span = m_R.ReadSpan();
    const size_t k_Bn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_Bounds.resize(k_Bn);
    for (size_t i = 0; i < k_Bn; ++i)
    {
        g.m_Bounds[i] = m_R.ReadString();
    }
    ReadOptType(g.m_ConstType);
    const uint32_t k_Flags = m_R.ReadU32();
    g.m_Linear = (k_Flags & (1u << 0u)) != 0;
    g.m_Ref = (k_Flags & (1u << 1u)) != 0;
    g.m_CopyBound = (k_Flags & (1u << 2u)) != 0;
    g.m_LinearBound = (k_Flags & (1u << 3u)) != 0;
    g.m_PlainBound = (k_Flags & (1u << 4u)) != 0;
    g.m_ShareBound = (k_Flags & (1u << 5u)) != 0;
    g.m_TransferBound = (k_Flags & (1u << 6u)) != 0;
    g.m_ReloadSafeBound = (k_Flags & (1u << 7u)) != 0;
    g.m_RecordBound = (k_Flags & (1u << 8u)) != 0;
    g.m_EnumBound = (k_Flags & (1u << 9u)) != 0;
    g.m_FnBoundMutable = (k_Flags & (1u << 10u)) != 0;
    g.m_FnBoundOnce = (k_Flags & (1u << 11u)) != 0;
    g.m_RequiresResultFree = (k_Flags & (1u << 12u)) != 0;
    g.m_RequiresSharedBorrows = (k_Flags & (1u << 13u)) != 0;
    g.m_NoDropBound = (k_Flags & (1u << 14u)) != 0;
    g.m_OwnedBound = (k_Flags & (1u << 15u)) != 0;
    g.m_FnBoundLending = (k_Flags & (1u << 16u)) != 0;
    ReadOptType(g.m_DefaultType);
    ReadType(g.m_Type);
    const size_t k_Ban = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_BoundArgs.resize(k_Ban);
    for (size_t i = 0; i < k_Ban; ++i)
    {
        if (m_R.ReadBool())
        {
            g.m_BoundArgs[i] = ReadTypeArgs();
        }
    }
    const size_t k_Ian = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_InterfaceArgs.resize(k_Ian);
    for (size_t i = 0; i < k_Ian; ++i)
    {
        const size_t k_Tn = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        g.m_InterfaceArgs[i].resize(k_Tn);
        for (size_t j = 0; j < k_Tn; ++j)
        {
            ReadType(g.m_InterfaceArgs[i][j]);
        }
    }
    ReadOptType(g.m_FnBound);
    ReadOptType(g.m_FnSignature);
    const size_t k_Pn = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_Projections.resize(k_Pn);
    for (size_t i = 0; i < k_Pn; ++i)
    {
        ReadGenericParam(g.m_Projections[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstDecoder::ReadGenericParams(std::vector<GenericParam>& out)
{
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    out.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadGenericParam(out[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

} // namespace Agni::SyntaxCodecInternal
