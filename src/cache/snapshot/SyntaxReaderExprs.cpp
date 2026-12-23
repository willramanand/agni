#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::SyntaxCodecInternal
{

auto AstDecoder::ReadOptExpr() -> AstPtr<Expr>
{
    if (!m_R.ReadBool() || m_R.m_Failed)
    {
        return nullptr;
    }
    auto e = MakeExpr<Expr>();
    ReadExpr(*e);
    return e;
}

auto AstDecoder::ReadOptStmt() -> AstPtr<Stmt>
{
    if (!m_R.ReadBool() || m_R.m_Failed)
    {
        return nullptr;
    }
    auto s = MakeStmt<Stmt>();
    ReadStmt(*s);
    return s;
}

void AstDecoder::ReadMatchPattern(MatchPattern& p)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    const uint8_t k_KindRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_KindRaw > static_cast<uint8_t>(MatchPattern::Kind::Variant))
    {
        m_R.Fail();
        return;
    }
    p.m_Kind = static_cast<MatchPattern::Kind>(k_KindRaw);
    p.m_Span = m_R.ReadSpan();
    p.m_Name = m_R.ReadString();
    ReadOptType(p.m_StructType);
    const size_t k_En = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    p.m_Entries.resize(k_En);
    for (size_t i = 0; i < k_En; ++i)
    {
        p.m_Entries[i].m_Key = m_R.ReadString();
        p.m_Entries[i].m_Span = m_R.ReadSpan();
        if (m_R.ReadBool())
        {
            p.m_Entries[i].m_Sub = std::make_shared<MatchPattern>();
            ReadMatchPattern(*p.m_Entries[i].m_Sub);
        }
    }
    const size_t k_Vn = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    p.m_Values.resize(k_Vn);
    for (size_t i = 0; i < k_Vn; ++i)
    {
        p.m_Values[i].m_Low = ReadOptExpr();
        p.m_Values[i].m_High = ReadOptExpr();
        p.m_Values[i].m_Span = m_R.ReadSpan();
        p.m_Values[i].m_Exclusive = m_R.ReadBool();
    }
    p.m_BoolVal = m_R.ReadBool();
    p.m_Arity = static_cast<size_t>(m_R.ReadVarUint());
    p.m_Rest = m_R.ReadBool();
}

void AstDecoder::ReadMatchArm(MatchArm& arm)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    m_R.m_ArmById.push_back(&arm);
    arm.m_Span = m_R.ReadSpan();
    arm.m_Variant = m_R.ReadString();
    const size_t k_Fn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Fields.resize(k_Fn);
    for (size_t i = 0; i < k_Fn; ++i)
    {
        arm.m_Fields[i] = m_R.ReadString();
    }
    const size_t k_Bn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Bindings.resize(k_Bn);
    for (size_t i = 0; i < k_Bn; ++i)
    {
        arm.m_Bindings[i] = m_R.ReadString();
    }
    const size_t k_Fin = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_FieldIndices.resize(k_Fin);
    for (size_t i = 0; i < k_Fin; ++i)
    {
        arm.m_FieldIndices[i] = static_cast<size_t>(m_R.ReadVarUint());
    }
    const size_t k_Sn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Symbols.resize(k_Sn);
    for (size_t i = 0; i < k_Sn; ++i)
    {
        arm.m_Symbols[i] = static_cast<int>(m_R.ReadVarInt());
    }
    const size_t k_Tn = m_R.Count(k_AstCodecMaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Types.resize(k_Tn);
    for (size_t i = 0; i < k_Tn; ++i)
    {
        ReadType(arm.m_Types[i]);
    }
    arm.m_VariantIndex = static_cast<size_t>(m_R.ReadVarUint());
    const uint8_t k_Flags = m_R.ReadU8();
    arm.m_Wildcard = (k_Flags & (1u << 0u)) != 0;
    arm.m_Terminates = (k_Flags & (1u << 1u)) != 0;
    arm.m_Positional = (k_Flags & (1u << 2u)) != 0;
    arm.m_IsStructPattern = (k_Flags & (1u << 3u)) != 0;
    const size_t k_Vn = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Values.resize(k_Vn);
    for (size_t i = 0; i < k_Vn; ++i)
    {
        arm.m_Values[i].m_Low = ReadOptExpr();
        arm.m_Values[i].m_High = ReadOptExpr();
        arm.m_Values[i].m_Span = m_R.ReadSpan();
        arm.m_Values[i].m_Exclusive = m_R.ReadBool();
    }
    if (m_R.ReadBool())
    {
        arm.m_Pattern = std::make_shared<MatchPattern>();
        ReadMatchPattern(*arm.m_Pattern);
    }
    const size_t k_Ppn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_PayloadPatterns.resize(k_Ppn);
    for (size_t i = 0; i < k_Ppn; ++i)
    {
        if (m_R.ReadBool())
        {
            arm.m_PayloadPatterns[i] = std::make_shared<MatchPattern>();
            ReadMatchPattern(*arm.m_PayloadPatterns[i]);
        }
    }
    arm.m_OrGroup = static_cast<uint32_t>(m_R.ReadVarUint());
    const size_t k_Altn = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    arm.m_Alternatives.resize(k_Altn);
    for (size_t i = 0; i < k_Altn; ++i)
    {
        auto& alt = arm.m_Alternatives[i];
        alt.m_Span = m_R.ReadSpan();
        alt.m_Variant = m_R.ReadString();
        const size_t k_Afn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        alt.m_Fields.resize(k_Afn);
        for (size_t j = 0; j < k_Afn; ++j)
        {
            alt.m_Fields[j] = m_R.ReadString();
        }
        const size_t k_Abn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        alt.m_Bindings.resize(k_Abn);
        for (size_t j = 0; j < k_Abn; ++j)
        {
            alt.m_Bindings[j] = m_R.ReadString();
        }
        const size_t k_Apn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        alt.m_PayloadPatterns.resize(k_Apn);
        for (size_t j = 0; j < k_Apn; ++j)
        {
            if (m_R.ReadBool())
            {
                alt.m_PayloadPatterns[j] = std::make_shared<MatchPattern>();
                ReadMatchPattern(*alt.m_PayloadPatterns[j]);
            }
        }
        alt.m_Positional = m_R.ReadBool();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    arm.m_Guard = ReadOptExpr();
    arm.m_Expr = ReadOptExpr();
    arm.m_Body = ReadOptStmt();
    ReadTargetPreds(arm.m_TargetConditions);
}

void AstDecoder::ReadExpr(Expr& e)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    m_R.m_ExprById.push_back(&e);
    const uint8_t k_KindRaw = m_R.ReadU8();
    const uint8_t k_LitRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_KindRaw > static_cast<uint8_t>(Expr::Kind::PointerMethod) ||
        k_LitRaw > static_cast<uint8_t>(Expr::Literal::DirEntries))
    {
        m_R.Fail();
        return;
    }
    e.m_Kind = static_cast<Expr::Kind>(k_KindRaw);
    e.m_Literal = static_cast<Expr::Literal>(k_LitRaw);
    e.m_Span = m_R.ReadSpan();
    e.m_Text = m_R.ReadString();
    const uint32_t k_Flags = m_R.ReadU32();
    const auto k_GetBit = [&](unsigned bit) noexcept
    {
        return (k_Flags & (uint32_t{1} << bit)) != 0;
    };
    e.m_Parenthesized = k_GetBit(0);
    e.m_RawValueRead = k_GetBit(1);
    e.m_RangeIndex = k_GetBit(2);
    e.m_RestDefaults = k_GetBit(3);
    e.m_TypeArgsOnType = k_GetBit(4);
    e.m_SelfSpelled = k_GetBit(5);
    e.m_ParamsPack = k_GetBit(6);
    e.m_BorrowCarried = k_GetBit(7);
    e.m_IsPlace = k_GetBit(8);
    e.m_MutablePlace = k_GetBit(9);
    e.m_RedundantCast = k_GetBit(11);
    e.m_UnionMember = k_GetBit(12);
    e.m_Terminates = k_GetBit(13);
    e.m_StatementMatch = k_GetBit(14);
    e.m_OperandsFirst = k_GetBit(15);
    e.m_FreshLoan = k_GetBit(16);
    e.m_CarriedView = k_GetBit(17);
    e.m_StoreResult = k_GetBit(18);
    e.m_MovesOpaqueInputs = k_GetBit(19);
    e.m_ScopedSpawn = k_GetBit(20);
    e.m_Interpolation = k_GetBit(21);
    e.m_Prechecked = k_GetBit(22);
    e.m_ResultConstructor = k_GetBit(23);
    e.m_LayoutQuery = k_GetBit(24);
    e.m_EmbedPending = k_GetBit(25);
    e.m_Autoref = k_GetBit(26);
    e.m_TypeLevelPath = k_GetBit(27);
    e.m_ContextualCall = k_GetBit(28);
    e.m_FieldShorthand = k_GetBit(29);
    const bool k_HasUpdateBase = k_GetBit(30);

    const uint16_t k_Ext = m_R.ReadU16();
    ReadType(e.m_Type);

    if (k_Ext & (1u << 0u))
    {
        const size_t k_An = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_Args.reserve(k_An);
        for (size_t i = 0; i < k_An; ++i)
        {
            e.m_Args.push_back(ReadOptExpr());
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    if (k_Ext & (1u << 1u))
    {
        const size_t k_Mn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_Arms.reserve(k_Mn);
        for (size_t i = 0; i < k_Mn; ++i)
        {
            if (m_R.ReadBool())
            {
                auto arm = MakeMatchArm<MatchArm>();
                ReadMatchArm(*arm);
                e.m_Arms.push_back(std::move(arm));
            }
            else
            {
                e.m_Arms.emplace_back(nullptr);
            }
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    if (k_Ext & (1u << 2u))
    {
        e.m_Count = ReadSharedExpr();
    }
    if (k_Ext & (1u << 3u))
    {
        Type ct;
        ReadType(ct);
        e.m_CastType = std::move(ct);
    }
    if (k_Ext & (1u << 4u))
    {
        e.m_Constant = m_R.ReadWideConst();
    }
    if (k_Ext & (1u << 5u))
    {
        e.m_FloatingConstant = m_R.ReadF64();
    }
    if (k_Ext & (1u << 6u))
    {
        e.m_Symbol = static_cast<int>(m_R.ReadVarInt());
        e.m_DynSlot = static_cast<int>(m_R.ReadVarInt());
        e.m_Wrap = static_cast<int>(m_R.ReadVarInt());
    }
    if (k_Ext & (1u << 7u))
    {
        e.m_LinkName = m_R.ReadString();
    }
    if (k_Ext & (1u << 8u))
    {
        e.m_TypeArgs = ReadTypeArgs();
    }
    if (k_Ext & (1u << 9u))
    {
        const size_t k_Ban = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        auto ba = std::make_shared<std::vector<Type>>(k_Ban);
        for (size_t i = 0; i < k_Ban; ++i)
        {
            ReadType((*ba)[i]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        e.m_BoundArguments = std::move(ba);
    }
    if (k_Ext & (1u << 10u))
    {
        if (m_R.ReadBool())
        {
            e.m_BorrowSource = static_cast<size_t>(m_R.ReadVarUint());
        }
        const size_t k_Bfn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_BorrowField.resize(k_Bfn);
        for (size_t i = 0; i < k_Bfn; ++i)
        {
            e.m_BorrowField[i] = static_cast<size_t>(m_R.ReadVarUint());
        }
        if (m_R.ReadBool())
        {
            const size_t k_Bsmn = m_R.Count(k_AstCodecMaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            auto bsm = std::make_shared<std::vector<size_t>>(k_Bsmn);
            for (size_t i = 0; i < k_Bsmn; ++i)
            {
                (*bsm)[i] = static_cast<size_t>(m_R.ReadVarUint());
            }
            e.m_BorrowSourcesMore = std::move(bsm);
        }
    }
    if (k_Ext & (1u << 11u))
    {
        e.m_PackedAlign = m_R.ReadVarUint();
        e.m_BitWidth = m_R.ReadVarUint();
        e.m_TreeDepth = static_cast<size_t>(m_R.ReadVarUint());
        e.m_ModuleSegments = static_cast<size_t>(m_R.ReadVarUint());
    }
    if (k_Ext & (1u << 12u))
    {
        const size_t k_Fnn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_FieldNames.resize(k_Fnn);
        for (size_t i = 0; i < k_Fnn; ++i)
        {
            e.m_FieldNames[i] = m_R.ReadString();
        }
        const size_t k_Fin = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_FieldIndices.resize(k_Fin);
        for (size_t i = 0; i < k_Fin; ++i)
        {
            e.m_FieldIndices[i] = static_cast<size_t>(m_R.ReadVarUint());
        }
    }
    if (k_Ext & (1u << 13u))
    {
        e.m_OwnerTypeArgs = ReadTypeArgs();
    }
    if (k_Ext & (1u << 14u))
    {
        e.m_SynthesizedDefaults = m_R.ReadU8();
    }
    if (k_HasUpdateBase)
    {
        e.m_UpdateBase = MakeExpr<Expr>();
        ReadExpr(*e.m_UpdateBase);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_UpdateBaseSpan = m_R.ReadSpan();
    }
}

void AstDecoder::ReadStmt(Stmt& s)
{
    const CodecReader::DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok || !m_R.CountNode())
    {
        return;
    }
    m_R.m_StmtById.push_back(&s);
    const uint8_t k_KindRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_KindRaw > static_cast<uint8_t>(Stmt::Kind::ConstFor))
    {
        m_R.Fail();
        return;
    }
    s.m_Kind = static_cast<Stmt::Kind>(k_KindRaw);
    const uint16_t k_Flags = m_R.ReadU16();
    s.m_MutableBinding = (k_Flags & (1u << 0u)) != 0;
    s.m_ValueFirst = (k_Flags & (1u << 1u)) != 0;
    s.m_UnsafeBlock = (k_Flags & (1u << 2u)) != 0;
    s.m_IfLetPattern = (k_Flags & (1u << 3u)) != 0;
    s.m_RangeFor = (k_Flags & (1u << 4u)) != 0;
    s.m_ForIn = (k_Flags & (1u << 5u)) != 0;
    s.m_ForExclusive = (k_Flags & (1u << 6u)) != 0;
    s.m_ForEnumerate = (k_Flags & (1u << 7u)) != 0;
    s.m_DestructurePart = (k_Flags & (1u << 8u)) != 0;
    s.m_DestructureEnd = (k_Flags & (1u << 9u)) != 0;
    s.m_AsyncLet = (k_Flags & (1u << 14u)) != 0;
    s.m_ConsumeSelf = (k_Flags & (1u << 15u)) != 0;
    s.m_Span = m_R.ReadSpan();
    s.m_Symbol = static_cast<int>(m_R.ReadVarInt());
    s.m_LoopDepth = static_cast<int>(m_R.ReadVarInt());
    s.m_Name = m_R.ReadString();
    if (k_Flags & (1u << 13u))
    {
        s.m_Op = m_R.ReadString();
        s.m_Label = m_R.ReadString();
    }
    if (k_Flags & (1u << 10u))
    {
        auto d = std::make_shared<Stmt::Destructure>();
        ReadType(d->m_Type);
        const size_t k_Fn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Fields.resize(k_Fn);
        for (size_t i = 0; i < k_Fn; ++i)
        {
            d->m_Fields[i] = m_R.ReadString();
        }
        const size_t k_Nn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Names.resize(k_Nn);
        for (size_t i = 0; i < k_Nn; ++i)
        {
            d->m_Names[i] = m_R.ReadString();
        }
        const size_t k_Sn = m_R.Count(k_AstCodecMaxVecItems, 2);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Spans.resize(k_Sn);
        for (size_t i = 0; i < k_Sn; ++i)
        {
            d->m_Spans[i] = m_R.ReadSpan();
        }
        const size_t k_In = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Indices.resize(k_In);
        for (size_t i = 0; i < k_In; ++i)
        {
            d->m_Indices[i] = static_cast<size_t>(m_R.ReadVarUint());
        }
        d->m_Arity = static_cast<size_t>(m_R.ReadVarUint());
        d->m_Rest = m_R.ReadBool();
        d->m_Tuple = m_R.ReadBool();
        d->m_AllowRef = m_R.ReadBool();
        s.m_Destructure = std::move(d);
    }
    if (k_Flags & (1u << 11u))
    {
        auto cf = std::make_shared<Stmt::ConstForInfo>();
        const uint8_t k_CfKind = m_R.ReadU8();
        if (m_R.m_Failed || k_CfKind > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig))
        {
            m_R.Fail();
            return;
        }
        cf->m_Kind = static_cast<Stmt::ConstForInfo::Kind>(k_CfKind);
        cf->m_VarName = m_R.ReadString();
        cf->m_VarSpan = m_R.ReadSpan();
        cf->m_ParamName = m_R.ReadString();
        ReadGenericParams(cf->m_Bounds);
        const size_t k_Ptn = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        cf->m_PrefixTypes.resize(k_Ptn);
        for (size_t i = 0; i < k_Ptn; ++i)
        {
            ReadType(cf->m_PrefixTypes[i]);
        }
        ReadType(cf->m_TargetType);
        ReadType(cf->m_FieldType);
        cf->m_ParentVariantSymbol = static_cast<int>(m_R.ReadVarInt());
        s.m_ConstFor = std::move(cf);
    }
    if (k_Flags & (1u << 12u))
    {
        Type ann;
        ReadType(ann);
        s.m_Annotation = std::move(ann);
    }
    ReadType(s.m_Type);
    s.m_Expr = ReadOptExpr();
    s.m_Condition = ReadOptExpr();
    s.m_Place = ReadOptExpr();
    const size_t k_Stn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    s.m_Statements.reserve(k_Stn);
    for (size_t i = 0; i < k_Stn; ++i)
    {
        s.m_Statements.push_back(ReadOptStmt());
        if (m_R.m_Failed)
        {
            return;
        }
    }
    s.m_Body = ReadOptStmt();
    s.m_Otherwise = ReadOptStmt();
    s.m_Init = ReadOptStmt();
    s.m_Increment = ReadOptStmt();
}

} // namespace Agni::SyntaxCodecInternal
