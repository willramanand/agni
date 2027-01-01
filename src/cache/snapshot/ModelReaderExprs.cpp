#include "cache/snapshot/ModelReader.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

auto AstReader::ReadOptExpr() -> E
{
    if (!m_R.ReadBool())
    {
        return nullptr;
    }
    auto e = MakeExpr();
    ReadExpr(*e);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    return e;
}

void AstReader::ReadMatchValuePattern(MatchValuePattern& vp)
{
    vp.m_Low = ReadOptExpr();
    vp.m_High = ReadOptExpr();
    vp.m_Span = m_R.ReadSpan();
    vp.m_Exclusive = m_R.ReadBool();
}

auto AstReader::ReadMatchPattern() -> std::shared_ptr<MatchPattern>
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return nullptr;
    }
    const AstArenaPauseGuard k_Pause;
    auto mp = std::make_shared<MatchPattern>();
    const uint8_t k_K = m_R.ReadU8();
    if (k_K > static_cast<uint8_t>(MatchPattern::Kind::Variant))
    {
        m_R.Fail();
        return nullptr;
    }
    mp->m_Kind = static_cast<MatchPattern::Kind>(k_K);
    mp->m_Span = m_R.ReadSpan();
    mp->m_Name = m_R.ReadString();
    ReadOptType(mp->m_StructType);
    const size_t k_En = m_R.Count(k_MaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    mp->m_Entries.resize(k_En);
    for (size_t i = 0; i < k_En; ++i)
    {
        mp->m_Entries[i].m_Key = m_R.ReadString();
        mp->m_Entries[i].m_Span = m_R.ReadSpan();
        if (m_R.ReadBool())
        {
            mp->m_Entries[i].m_Sub = ReadMatchPattern();
            if (m_R.m_Failed)
            {
                return nullptr;
            }
        }
    }
    const size_t k_Vn = m_R.Count(k_MaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    mp->m_Values.resize(k_Vn);
    for (size_t i = 0; i < k_Vn; ++i)
    {
        ReadMatchValuePattern(mp->m_Values[i]);
        if (m_R.m_Failed)
        {
            return nullptr;
        }
    }
    mp->m_BoolVal = m_R.ReadBool();
    mp->m_Arity = static_cast<size_t>(m_R.ReadVarUint());
    mp->m_Rest = m_R.ReadBool();
    return mp;
}

void AstReader::ReadMatchArm(MatchArm& arm)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    arm.m_Span = m_R.ReadSpan();
    arm.m_Variant = m_R.ReadString();
    const auto k_ReadStrs = [&](std::vector<std::string>& v)
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        v.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            v[i] = m_R.ReadString();
        }
    };
    k_ReadStrs(arm.m_Fields);
    k_ReadStrs(arm.m_Bindings);
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_FieldIndices.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            arm.m_FieldIndices[i] = static_cast<size_t>(m_R.ReadVarUint());
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_Symbols.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            arm.m_Symbols[i] = static_cast<int>(m_R.ReadVarInt());
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_Types.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadType(arm.m_Types[i], false);
        }
    }
    arm.m_VariantIndex = static_cast<size_t>(m_R.ReadVarUint());
    const uint8_t k_Flags = m_R.ReadU8();
    arm.m_Wildcard = (k_Flags & (1u << 0u)) != 0;
    arm.m_Terminates = (k_Flags & (1u << 1u)) != 0;
    arm.m_Positional = (k_Flags & (1u << 2u)) != 0;
    arm.m_IsStructPattern = (k_Flags & (1u << 3u)) != 0;
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_Values.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadMatchValuePattern(arm.m_Values[i]);
        }
    }
    if (m_R.ReadBool())
    {
        arm.m_Pattern = ReadMatchPattern();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_PayloadPatterns.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            if (m_R.ReadBool())
            {
                arm.m_PayloadPatterns[i] = ReadMatchPattern();
                if (m_R.m_Failed)
                {
                    return;
                }
            }
        }
    }
    arm.m_OrGroup = static_cast<uint32_t>(m_R.ReadVarUint());
    {
        const size_t k_Altn = m_R.Count(k_MaxVecItems, 4);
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
            k_ReadStrs(alt.m_Fields);
            k_ReadStrs(alt.m_Bindings);
            const size_t k_Apn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            alt.m_PayloadPatterns.resize(k_Apn);
            for (size_t j = 0; j < k_Apn; ++j)
            {
                if (m_R.ReadBool())
                {
                    alt.m_PayloadPatterns[j] = ReadMatchPattern();
                    if (m_R.m_Failed)
                    {
                        return;
                    }
                }
            }
            alt.m_Positional = m_R.ReadBool();
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_FieldPaths.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            const size_t k_Pn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            arm.m_FieldPaths[i].resize(k_Pn);
            for (size_t j = 0; j < k_Pn; ++j)
            {
                arm.m_FieldPaths[i][j] = static_cast<size_t>(m_R.ReadVarUint());
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_FieldTests.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& ft = arm.m_FieldTests[i];
            const size_t k_Pn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            ft.m_Path.resize(k_Pn);
            for (size_t j = 0; j < k_Pn; ++j)
            {
                ft.m_Path[j] = static_cast<size_t>(m_R.ReadVarUint());
            }
            const size_t k_Rn = m_R.Count(k_MaxVecItems, 2);
            if (m_R.m_Failed)
            {
                return;
            }
            ft.m_Ranges.resize(k_Rn);
            for (size_t j = 0; j < k_Rn; ++j)
            {
                ft.m_Ranges[j].m_Low = m_R.ReadWide();
                ft.m_Ranges[j].m_High = m_R.ReadWide();
            }
            ReadType(ft.m_Type, false);
            ft.m_IsBool = m_R.ReadBool();
            ft.m_BoolVal = m_R.ReadBool();
            ft.m_Span = m_R.ReadSpan();
            ft.m_IsTag = m_R.ReadBool();
            ft.m_Tag = static_cast<size_t>(m_R.ReadVarUint());
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        arm.m_DropPaths.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            const size_t k_Pn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            arm.m_DropPaths[i].first.resize(k_Pn);
            for (size_t j = 0; j < k_Pn; ++j)
            {
                arm.m_DropPaths[i].first[j] = static_cast<size_t>(m_R.ReadVarUint());
            }
            ReadType(arm.m_DropPaths[i].second, false);
        }
    }
    arm.m_Guard = ReadOptExpr();
    arm.m_Expr = ReadOptExpr();
    arm.m_Body = ReadOptStmt();
    ReadTargetPreds(arm.m_TargetConditions);
}

void AstReader::ReadExpr(Expr& e)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    const uint8_t k_K = m_R.ReadU8();
    const uint8_t k_Lit = m_R.ReadU8();
    if (m_R.m_Failed || k_K > static_cast<uint8_t>(Expr::Kind::PointerMethod) ||
        k_Lit > static_cast<uint8_t>(Expr::Literal::DirEntries))
    {
        m_R.Fail();
        return;
    }
    e.m_Kind = static_cast<Expr::Kind>(k_K);
    e.m_Literal = static_cast<Expr::Literal>(k_Lit);
    e.m_Span = m_R.ReadSpan();
    e.m_Text = m_R.ReadString();
    const uint32_t k_Flags = static_cast<uint32_t>(m_R.ReadVarUint());
    const uint16_t k_Ext = m_R.ReadU16();
    if (m_R.m_Failed)
    {
        return;
    }
    e.m_Parenthesized = (k_Flags & (1u << 0u)) != 0;
    e.m_RawValueRead = (k_Flags & (1u << 1u)) != 0;
    e.m_RangeIndex = (k_Flags & (1u << 2u)) != 0;
    e.m_RestDefaults = (k_Flags & (1u << 3u)) != 0;
    e.m_TypeArgsOnType = (k_Flags & (1u << 4u)) != 0;
    e.m_SelfSpelled = (k_Flags & (1u << 5u)) != 0;
    e.m_ParamsPack = (k_Flags & (1u << 6u)) != 0;
    e.m_BorrowCarried = (k_Flags & (1u << 7u)) != 0;
    e.m_IsPlace = (k_Flags & (1u << 8u)) != 0;
    e.m_MutablePlace = (k_Flags & (1u << 9u)) != 0;
    e.m_RedundantCast = (k_Flags & (1u << 11u)) != 0;
    e.m_UnionMember = (k_Flags & (1u << 12u)) != 0;
    e.m_Terminates = (k_Flags & (1u << 13u)) != 0;
    e.m_StatementMatch = (k_Flags & (1u << 14u)) != 0;
    e.m_OperandsFirst = (k_Flags & (1u << 15u)) != 0;
    e.m_FreshLoan = (k_Flags & (1u << 16u)) != 0;
    e.m_CarriedView = (k_Flags & (1u << 17u)) != 0;
    e.m_StoreResult = (k_Flags & (1u << 18u)) != 0;
    e.m_ScopedSpawn = (k_Flags & (1u << 19u)) != 0;
    e.m_Interpolation = (k_Flags & (1u << 20u)) != 0;
    e.m_Prechecked = (k_Flags & (1u << 21u)) != 0;
    e.m_ResultConstructor = (k_Flags & (1u << 22u)) != 0;
    e.m_LayoutQuery = (k_Flags & (1u << 23u)) != 0;
    e.m_EmbedPending = (k_Flags & (1u << 24u)) != 0;
    e.m_MovesOpaqueInputs = (k_Flags & (1u << 25u)) != 0;
    e.m_Autoref = (k_Flags & (1u << 26u)) != 0;
    e.m_TypeLevelPath = (k_Flags & (1u << 27u)) != 0;
    e.m_ContextualCall = (k_Flags & (1u << 28u)) != 0;
    e.m_FieldShorthand = (k_Flags & (1u << 29u)) != 0;
    const bool k_HasUpdateBase = (k_Flags & (1u << 30u)) != 0;

    ReadType(e.m_Type, false);
    if (k_Ext & (1u << 0u))
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_Args.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            e.m_Args[i] = ReadOptExpr();
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    if (k_Ext & (1u << 1u))
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_Arms.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            if (m_R.ReadBool())
            {
                e.m_Arms[i] = MakeMatchArm();
                ReadMatchArm(*e.m_Arms[i]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
        }
    }
    if (k_Ext & (1u << 2u))
    {
        const AstArenaPauseGuard k_Pause;
        auto c = std::make_shared<Expr>();
        ReadExpr(*c);
        e.m_Count = std::move(c);
    }
    if (k_Ext & (1u << 3u))
    {
        Type ct;
        ReadType(ct, false);
        e.m_CastType = std::move(ct);
    }
    if (k_Ext & (1u << 4u))
    {
        e.m_Constant = m_R.ReadWide();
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

    StdSnapshotUnitFixups::ExprPtrFixup efix;
    efix.m_Expr = &e;
    bool needEfix = false;
    if (k_Ext & (1u << 9u))
    {
        auto ic = ReadInstanceCallRaw();
        if (m_Fixups)
        {
            efix.m_InstanceCall = std::move(ic);
            needEfix = true;
        }
        else if (m_LiveByMod && m_LiveProgram)
        {
            auto made = std::make_shared<InstanceCall>();
            made->m_Generic = ResolveFn(ic.first);
            if (!made->m_Generic)
            {
                m_R.Fail();
                return;
            }
            made->m_Args = std::move(ic.second);
            e.m_InstanceCall = std::move(made);
        }
    }
    if (k_Ext & (1u << 10u))
    {
        auto bi = ReadIfaceRef();
        auto di = ReadIfaceRef();
        if (!bi.m_ModuleName.empty())
        {
            if (m_Fixups)
            {
                efix.m_BoundIface = std::move(bi);
                needEfix = true;
            }
            else
            {
                e.m_BoundInterface = ResolveIface(bi).second;
                if (!e.m_BoundInterface)
                {
                    m_R.Fail();
                    return;
                }
            }
        }
        if (!di.m_ModuleName.empty())
        {
            if (m_Fixups)
            {
                efix.m_DynIface = std::move(di);
                needEfix = true;
            }
            else
            {
                e.m_DynInterface = ResolveIface(di).second;
                if (!e.m_DynInterface)
                {
                    m_R.Fail();
                    return;
                }
            }
        }
        if (m_R.ReadBool())
        {
            const size_t k_N = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            if (m_Fixups)
            {
                efix.m_HasDynSlotCalls = true;
                efix.m_DynSlotCalls.resize(k_N);
                for (size_t i = 0; i < k_N; ++i)
                {
                    if (m_R.ReadBool())
                    {
                        efix.m_DynSlotCalls[i] = ReadInstanceCallRaw();
                    }
                }
                needEfix = true;
            }
            else
            {
                auto vec = std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
                vec->resize(k_N);
                for (size_t i = 0; i < k_N; ++i)
                {
                    if (m_R.ReadBool())
                    {
                        auto ic = ReadInstanceCallRaw();
                        auto made = std::make_shared<InstanceCall>();
                        made->m_Generic = ResolveFn(ic.first);
                        if (!made->m_Generic)
                        {
                            m_R.Fail();
                            return;
                        }
                        made->m_Args = std::move(ic.second);
                        (*vec)[i] = std::move(made);
                    }
                }
                e.m_DynSlotCalls = std::move(vec);
            }
        }
        if (m_R.ReadBool())
        {
            const size_t k_N = m_R.Count(k_MaxVecItems, 3);
            if (m_R.m_Failed)
            {
                return;
            }
            auto ba = std::make_shared<std::vector<Type>>();
            ba->resize(k_N);
            for (size_t i = 0; i < k_N; ++i)
            {
                ReadType((*ba)[i], false);
            }
            e.m_BoundArguments = std::move(ba);
        }
    }
    if (needEfix && m_Fixups)
    {
        m_Fixups->m_ExprPtrs.push_back(std::move(efix));
    }
    if (k_Ext & (1u << 11u))
    {
        if (m_R.ReadBool())
        {
            e.m_BorrowSource = static_cast<size_t>(m_R.ReadVarUint());
        }
        const size_t k_Bfn = m_R.Count(k_MaxVecItems, 1);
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
            const size_t k_Bmn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            auto bm = std::make_shared<std::vector<size_t>>();
            bm->resize(k_Bmn);
            for (size_t i = 0; i < k_Bmn; ++i)
            {
                (*bm)[i] = static_cast<size_t>(m_R.ReadVarUint());
            }
            e.m_BorrowSourcesMore = std::move(bm);
        }
        e.m_StoreInto = ReadStorePlan();
    }
    if (k_Ext & (1u << 12u))
    {
        e.m_PackedAlign = m_R.ReadVarUint();
        e.m_BitWidth = m_R.ReadVarUint();
        e.m_TreeDepth = static_cast<size_t>(m_R.ReadVarUint());
        e.m_ModuleSegments = static_cast<size_t>(m_R.ReadVarUint());
    }
    if (k_Ext & (1u << 13u))
    {
        const size_t k_Fnn = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_FieldNames.resize(k_Fnn);
        for (size_t i = 0; i < k_Fnn; ++i)
        {
            e.m_FieldNames[i] = m_R.ReadString();
        }
        const size_t k_Fin = m_R.Count(k_MaxVecItems, 1);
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
    if (k_Ext & (1u << 14u))
    {
        e.m_OwnerTypeArgs = ReadTypeArgs();
    }
    if (k_Ext & (1u << 15u))
    {
        e.m_SynthesizedDefaults = m_R.ReadU8();
    }
    if (k_HasUpdateBase)
    {
        e.m_UpdateBase = MakeExpr();
        ReadExpr(*e.m_UpdateBase);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_UpdateBaseSpan = m_R.ReadSpan();
    }
}

auto AstReader::ReadOptStmt() -> S
{
    if (!m_R.ReadBool())
    {
        return nullptr;
    }
    auto s = MakeStmt();
    ReadStmt(*s);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    return s;
}

void AstReader::ReadStmt(Stmt& s)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    const uint8_t k_K = m_R.ReadU8();
    if (m_R.m_Failed || k_K > static_cast<uint8_t>(Stmt::Kind::ConstFor))
    {
        m_R.Fail();
        return;
    }
    s.m_Kind = static_cast<Stmt::Kind>(k_K);
    const uint16_t k_Flags = m_R.ReadU16();
    if (m_R.m_Failed)
    {
        return;
    }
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
        ReadType(d->m_Type, false);
        const size_t k_Fn = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Fields.resize(k_Fn);
        for (size_t i = 0; i < k_Fn; ++i)
        {
            d->m_Fields[i] = m_R.ReadString();
        }
        const size_t k_Nn = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Names.resize(k_Nn);
        for (size_t i = 0; i < k_Nn; ++i)
        {
            d->m_Names[i] = m_R.ReadString();
        }
        const size_t k_Sn = m_R.Count(k_MaxVecItems, 2);
        if (m_R.m_Failed)
        {
            return;
        }
        d->m_Spans.resize(k_Sn);
        for (size_t i = 0; i < k_Sn; ++i)
        {
            d->m_Spans[i] = m_R.ReadSpan();
        }
        const size_t k_In = m_R.Count(k_MaxVecItems, 1);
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
        const uint8_t k_Ck = m_R.ReadU8();
        if (k_Ck > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig))
        {
            m_R.Fail();
            return;
        }
        cf->m_Kind = static_cast<Stmt::ConstForInfo::Kind>(k_Ck);
        cf->m_VarName = m_R.ReadString();
        cf->m_VarSpan = m_R.ReadSpan();
        cf->m_ParamName = m_R.ReadString();
        ReadGenericParams(cf->m_Bounds);
        const size_t k_Pn = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        cf->m_PrefixTypes.resize(k_Pn);
        for (size_t i = 0; i < k_Pn; ++i)
        {
            ReadType(cf->m_PrefixTypes[i], false);
        }
        ReadType(cf->m_TargetType, false);
        ReadType(cf->m_FieldType, false);
        cf->m_ParentVariantSymbol = static_cast<int>(m_R.ReadVarInt());
        s.m_ConstFor = std::move(cf);
    }
    if (k_Flags & (1u << 12u))
    {
        Type at;
        ReadType(at, false);
        s.m_Annotation = std::move(at);
    }
    ReadType(s.m_Type, false);
    s.m_Expr = ReadOptExpr();
    s.m_Condition = ReadOptExpr();
    s.m_Place = ReadOptExpr();
    const size_t k_Stn = m_R.Count(k_MaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    s.m_Statements.resize(k_Stn);
    for (size_t i = 0; i < k_Stn; ++i)
    {
        s.m_Statements[i] = ReadOptStmt();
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

} // namespace Agni::SnapshotInternal
