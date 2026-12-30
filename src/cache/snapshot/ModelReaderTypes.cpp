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
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

void AstReader::ReadTypeArg(TypeArgument& a)
{
    ReadType(a.m_Type, false);
    if (auto e =
            [&]
        {
            const AstArenaPauseGuard k_Pause;
            return ReadOptExpr();
        }())
    {
        a.m_Value = ToSharedExpr(std::move(e));
    }
    a.m_Span = m_R.ReadSpan();
    a.m_Resolved = m_R.ReadBool();
}

auto AstReader::ReadTypeArgs() -> std::shared_ptr<const TypeArguments>
{
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    auto vec = std::make_shared<TypeArguments>();
    vec->resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadTypeArg((*vec)[i]);
        if (m_R.m_Failed)
        {
            return nullptr;
        }
    }
    return vec;
}

void AstReader::ReadType(Type& t, bool ownTraits)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    const uint16_t k_Flags = m_R.ReadU16();
    if (m_R.m_Failed)
    {
        return;
    }
    const uint8_t k_Form = static_cast<uint8_t>(k_Flags & 0x0Fu);
    if (k_Form > static_cast<uint8_t>(Type::Form::Tuple))
    {
        m_R.Fail();
        return;
    }
    t.m_Form = static_cast<Type::Form>(k_Form);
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
        const AstArenaPauseGuard k_Pause;
        auto ex = std::make_shared<Expr>();
        ReadExpr(*ex);
        t.m_LengthExpr = std::move(ex);
    }
    if (k_Flags & (1u << 9u))
    {
        auto el = std::make_shared<Type>();
        ReadType(*el, false);
        t.m_Element = std::move(el);
    }
    if (k_Flags & (1u << 10u))
    {
        auto er = std::make_shared<Type>();
        ReadType(*er, false);
        t.m_Error = std::move(er);
    }
    if (k_Flags & (1u << 11u))
    {
        const auto k_Packed = m_R.ReadVarUint();
        if ((k_Packed >> 20u) > static_cast<uint64_t>(LiteralRole::WText))
        {
            m_R.Fail();
            return;
        }
        const auto k_Tbits = static_cast<uint32_t>(k_Packed);
        if (ownTraits)
        {
            t.m_Traits = std::make_shared<TypeTraits>(UnpackTraits(k_Tbits));
        }
        else
        {
            t.m_Traits = m_R.InternTraits(k_Tbits);
        }
    }
    if (k_Flags & (1u << 12u))
    {
        t.m_Args = ReadTypeArgs();
    }
    if (k_Flags & (1u << 13u))
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        auto ps = std::make_shared<std::vector<Type>>();
        ps->resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadType((*ps)[i], false);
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

void AstReader::ReadOptType(OptionalType& ot)
{
    if (m_R.ReadBool())
    {
        Type t;
        ReadType(t, false);
        ot = std::move(t);
    }
    else
    {
        ot.Reset();
    }
}

void AstReader::ReadGenericParam(GenericParam& g)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    g.m_Name = m_R.ReadString();
    g.m_Span = m_R.ReadSpan();
    const size_t k_Bn = m_R.Count(k_MaxVecItems, 1);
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
    ReadOptType(g.m_DefaultType);
    ReadType(g.m_Type, false);
    const size_t k_In = m_R.Count(k_MaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    if (k_In > 0)
    {
        std::vector<SnapIfaceRef> refs(k_In);
        for (size_t i = 0; i < k_In; ++i)
        {
            refs[i] = ReadIfaceRef();
        }
        if (m_Fixups)
        {
            m_Fixups->m_GenericParamIfaces.push_back({&g, std::move(refs)});
        }
        else if (m_LiveByMod && m_LiveProgram)
        {
            g.m_Interfaces.reserve(k_In);
            for (const auto& ref : refs)
            {
                const auto k_Resolved = ResolveIface(ref);
                if (!k_Resolved.second)
                {
                    m_R.Fail();
                    return;
                }
                g.m_Interfaces.push_back(k_Resolved);
            }
        }
    }
    const uint16_t k_Flags = m_R.ReadU16();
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
    g.m_FnBoundLending = (k_Flags & (1u << 15u)) != 0;
    if (k_Flags & (1u << 14u))
    {
        auto unit = ReadUnitRef();
        auto site = std::make_shared<ValueRequirement>();
        site->m_Span = m_R.ReadSpan();
        const auto k_Kind = m_R.ReadU8();
        if (k_Kind > std::to_underlying(ValueRequirement::Kind::OwnerPayload))
        {
            m_R.Fail();
            return;
        }
        site->m_Kind = static_cast<ValueRequirement::Kind>(k_Kind);
        if (m_Fixups)
        {
            m_Fixups->m_ValueRequirements.push_back({site, std::move(unit)});
        }
        else
        {
            site->m_Unit = ResolveUnit(unit);
            if (!site->m_Unit || site->m_Span.m_Start >= site->m_Span.m_End ||
                site->m_Span.m_End > site->m_Unit->m_Source->m_Text.size())
            {
                m_R.Fail();
                return;
            }
        }
        g.m_RequiresValue = std::move(site);
    }

    const size_t k_Ban = m_R.Count(k_MaxVecItems, 1);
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
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    const size_t k_Ian = m_R.Count(k_MaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_InterfaceArgs.resize(k_Ian);
    for (size_t i = 0; i < k_Ian; ++i)
    {
        const size_t k_Tn = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        g.m_InterfaceArgs[i].resize(k_Tn);
        for (size_t j = 0; j < k_Tn; ++j)
        {
            ReadType(g.m_InterfaceArgs[i][j], false);
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    ReadOptType(g.m_FnBound);
    ReadOptType(g.m_FnSignature);
    const size_t k_Members = m_R.Count(k_MaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    g.m_ResultMembers.resize(k_Members);
    for (auto& member : g.m_ResultMembers)
    {
        member.m_Name = m_R.ReadString();
        bool wrapped = false;
        auto target = ReadFnRef(&wrapped);
        if (target.m_Kind != 0)
        {
            if (!m_Fixups)
            {
                m_R.Fail();
                return;
            }
            member.m_Parameter = static_cast<size_t>(m_R.ReadVarUint());
            if (wrapped)
            {
                Type wrapper;
                ReadType(wrapper, false);
                member.m_Wrapper = std::move(wrapper);
            }
            m_Fixups->m_ResultMembers.push_back({&member, std::move(target)});
        }
    }
    const size_t k_Pn = m_R.Count(k_MaxVecItems, 4);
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

void AstReader::ReadGenericParams(std::vector<GenericParam>& v)
{
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    v.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadGenericParam(v[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

auto AstReader::ReadStorePlan() -> StorePlan
{
    if (!m_R.ReadBool())
    {
        return nullptr;
    }
    const size_t k_N = m_R.Count(k_MaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return nullptr;
    }
    auto vec = std::make_shared<std::vector<StoreInto>>();
    vec->resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        auto& si = (*vec)[i];
        si.m_Dest = static_cast<size_t>(m_R.ReadVarUint());
        const uint8_t k_Flags = m_R.ReadU8();
        si.m_Exact = (k_Flags & 1u) != 0;
        si.m_Whole = (k_Flags & 2u) != 0;
        si.m_Opaque = (k_Flags & 4u) != 0;
        const size_t k_Sn = m_R.Count(k_MaxVecItems, 2);
        if (m_R.m_Failed)
        {
            return nullptr;
        }
        si.m_Sources.resize(k_Sn);
        for (size_t j = 0; j < k_Sn; ++j)
        {
            si.m_Sources[j].m_Index = static_cast<size_t>(m_R.ReadVarUint());
            const uint8_t k_Sk = m_R.ReadU8();
            if (k_Sk > static_cast<uint8_t>(StoreInto::Kind::Other))
            {
                m_R.Fail();
                return nullptr;
            }
            si.m_Sources[j].m_Kind = static_cast<StoreInto::Kind>(k_Sk);
        }
    }
    return vec;
}

auto AstReader::ReadInstanceCallRaw() -> std::pair<SnapFnRef, std::vector<Type>>
{
    std::pair<SnapFnRef, std::vector<Type>> out;
    out.first = ReadFnRef();
    const size_t k_N = m_R.Count(k_MaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return out;
    }
    out.second.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadType(out.second[i], false);
        if (m_R.m_Failed)
        {
            return out;
        }
    }
    return out;
}

} // namespace Agni::SnapshotInternal
