#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstDecoder::ReadField(Field& f)
{
    f.m_Name = m_R.ReadString();
    ReadType(f.m_Type);
    f.m_Span = m_R.ReadSpan();
    f.m_PublicSymbol = m_R.ReadBool();
    f.m_PackageOnly = m_R.ReadBool();
    f.m_Doc = m_R.ReadSpan();
    ReadBuiltinAnns(f.m_Annotations);
    ReadUserAnns(f.m_UserAnnotations);
    f.m_HasDefault = m_R.ReadBool();
}

void AstDecoder::ReadAssocType(AssociatedType& at)
{
    at.m_Name = m_R.ReadString();
    ReadOptType(at.m_Type);
    at.m_Span = m_R.ReadSpan();
    ReadOptType(at.m_Resolved);
    at.m_Ref = m_R.ReadBool();
    at.m_Doc = m_R.ReadSpan();
    if (m_R.ReadBool())
    {
        const uint64_t k_H = m_R.ReadVarUint();
        if (m_R.m_Failed || k_H > m_R.m_SourceSize)
        {
            m_R.Fail();
            return;
        }
        at.m_Head = static_cast<size_t>(k_H);
    }
    else
    {
        at.m_Head = std::string::npos;
    }
    ReadGenericParams(at.m_Bound);
    at.m_BoundResolved = m_R.ReadBool();
}

void AstDecoder::ReadModule(Module& m)
{
    m.m_Name = m_R.ReadString();
    m.m_DeclaredStdRoot = m_R.ReadSpan();
    m.m_Doc = m_R.ReadSpan();
    m.m_Inactive = m_R.ReadBool();

    const size_t k_Fnn = m_R.Count(k_AstCodecMaxVecItems, 16);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Functions.resize(k_Fnn);
    for (size_t i = 0; i < k_Fnn; ++i)
    {
        ReadFunction(m.m_Functions[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Cn = m_R.Count(k_AstCodecMaxVecItems, 8);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Constants.resize(k_Cn);
    for (size_t i = 0; i < k_Cn; ++i)
    {
        auto& c = m.m_Constants[i];
        c.m_Name = m_R.ReadString();
        c.m_LinkName = m_R.ReadString();
        ReadType(c.m_Type);
        c.m_Expr = ReadOptExpr();
        c.m_Span = m_R.ReadSpan();
        c.m_PublicSymbol = m_R.ReadBool();
        c.m_Symbol = static_cast<int>(m_R.ReadVarInt());
        ReadTargetPreds(c.m_TargetConditions);
        c.m_Poisoned = m_R.ReadBool();
        c.m_Placeholder = m_R.ReadBool();
        c.m_Late = m_R.ReadBool();
        c.m_Doc = m_R.ReadSpan();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_An = m_R.Count(k_AstCodecMaxVecItems, 8);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Aliases.resize(k_An);
    for (size_t i = 0; i < k_An; ++i)
    {
        auto& a = m.m_Aliases[i];
        a.m_Name = m_R.ReadString();
        ReadType(a.m_Target);
        a.m_Span = m_R.ReadSpan();
        a.m_PublicSymbol = m_R.ReadBool();
        ReadTargetPreds(a.m_TargetConditions);
        ReadGenericParams(a.m_Generics);
        ReadOptType(a.m_Resolved);
        a.m_Active = m_R.ReadBool();
        a.m_Level = static_cast<size_t>(m_R.ReadVarUint());
        a.m_Depth = static_cast<size_t>(m_R.ReadVarUint());
        a.m_ResultPositions = static_cast<size_t>(m_R.ReadVarUint());
        a.m_Poisoned = m_R.ReadBool();
        a.m_Placeholder = m_R.ReadBool();
        a.m_Doc = m_R.ReadSpan();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Imn = m_R.Count(k_AstCodecMaxVecItems, 6);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Imports.resize(k_Imn);
    for (size_t i = 0; i < k_Imn; ++i)
    {
        auto& im = m.m_Imports[i];
        im.m_Path = m_R.ReadString();
        im.m_Alias = m_R.ReadString();
        im.m_Span = m_R.ReadSpan();
        ReadTargetPreds(im.m_TargetConditions);
        im.m_PublicSymbol = m_R.ReadBool();
        im.m_CHeader = m_R.ReadString();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Sn = m_R.Count(k_AstCodecMaxVecItems, 16);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Structures.resize(k_Sn);
    for (size_t i = 0; i < k_Sn; ++i)
    {
        auto& st = m.m_Structures[i];
        st.m_Span = m_R.ReadSpan();
        st.m_Doc = m_R.ReadSpan();
        const size_t k_Fldn = m_R.Count(k_AstCodecMaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_Fields.resize(k_Fldn);
        for (size_t j = 0; j < k_Fldn; ++j)
        {
            ReadField(st.m_Fields[j]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        ReadGenericParams(st.m_Generics);
        const size_t k_Wfn = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_WrittenFields.resize(k_Wfn);
        for (size_t j = 0; j < k_Wfn; ++j)
        {
            ReadType(st.m_WrittenFields[j]);
        }
        const size_t k_Ian = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_InstanceArgs.resize(k_Ian);
        for (size_t j = 0; j < k_Ian; ++j)
        {
            ReadType(st.m_InstanceArgs[j]);
        }
        ReadTargetPreds(st.m_TargetConditions);
        ReadBuiltinAnns(st.m_Annotations);
        ReadUserAnns(st.m_UserAnnotations);
        st.m_MetaAnnotationTargets = m_R.ReadU8();
        const size_t k_Cmn = m_R.Count(k_AstCodecMaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_CEnumMembers.resize(k_Cmn);
        for (size_t j = 0; j < k_Cmn; ++j)
        {
            st.m_CEnumMembers[j].m_Name = m_R.ReadString();
            st.m_CEnumMembers[j].m_Value = m_R.ReadString();
            st.m_CEnumMembers[j].m_Span = m_R.ReadSpan();
        }
        const size_t k_Lcn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_LinearConsumers.resize(k_Lcn);
        for (size_t j = 0; j < k_Lcn; ++j)
        {
            st.m_LinearConsumers[j] = m_R.ReadString();
        }
        st.m_Name = m_R.ReadString();
        st.m_ModuleName = m_R.ReadString();
        ReadType(st.m_Type);
        const uint32_t k_Sflags = m_R.ReadU32();
        const auto k_Sbit = [&](unsigned bit) noexcept
        {
            return (k_Sflags & (uint32_t{1} << bit)) != 0;
        };
        st.m_PublicSymbol = k_Sbit(0);
        st.m_RootMade = k_Sbit(1);
        st.m_NonRootUsed = k_Sbit(2);
        st.m_Poisoned = k_Sbit(3);
        st.m_Placeholder = k_Sbit(4);
        st.m_CLayout = k_Sbit(5);
        st.m_Reflect = k_Sbit(6);
        st.m_CUnion = k_Sbit(7);
        st.m_RefStruct = k_Sbit(8);
        st.m_Tuple = k_Sbit(9);
        st.m_Linear = k_Sbit(10);
        st.m_ClosureMutable = k_Sbit(11);
        st.m_ClosureOnce = k_Sbit(12);
        st.m_Distinct = k_Sbit(13);
        st.m_CEnum = k_Sbit(14);
        st.m_COpaque = k_Sbit(15);
        st.m_UnsafeShare = k_Sbit(16);
        st.m_UnsafeTransfer = k_Sbit(17);
        st.m_UnsafeReloadSafe = k_Sbit(18);
        const size_t k_Shn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_ShareNeeds.resize(k_Shn);
        for (size_t j = 0; j < k_Shn; ++j)
        {
            st.m_ShareNeeds[j] = m_R.ReadU8();
        }
        const size_t k_Trn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_TransferNeeds.resize(k_Trn);
        for (size_t j = 0; j < k_Trn; ++j)
        {
            st.m_TransferNeeds[j] = m_R.ReadU8();
        }
        const size_t k_Rsn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        st.m_ReloadSafeNeeds.resize(k_Rsn);
        for (size_t j = 0; j < k_Rsn; ++j)
        {
            st.m_ReloadSafeNeeds[j] = m_R.ReadU8();
        }
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Enn = m_R.Count(k_AstCodecMaxVecItems, 16);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Enumerations.resize(k_Enn);
    for (size_t i = 0; i < k_Enn; ++i)
    {
        auto& en = m.m_Enumerations[i];
        en.m_Name = m_R.ReadString();
        en.m_ModuleName = m_R.ReadString();
        ReadType(en.m_Type);
        en.m_Span = m_R.ReadSpan();
        en.m_PublicSymbol = m_R.ReadBool();
        ReadOptType(en.m_ReprType);
        en.m_ReprSpan = m_R.ReadSpan();
        const size_t k_Vn = m_R.Count(k_AstCodecMaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        en.m_Variants.resize(k_Vn);
        for (size_t j = 0; j < k_Vn; ++j)
        {
            auto& v = en.m_Variants[j];
            v.m_Name = m_R.ReadString();
            v.m_Span = m_R.ReadSpan();
            const size_t k_Fldn = m_R.Count(k_AstCodecMaxVecItems, 8);
            if (m_R.m_Failed)
            {
                return;
            }
            v.m_Fields.resize(k_Fldn);
            for (size_t k = 0; k < k_Fldn; ++k)
            {
                ReadField(v.m_Fields[k]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
            v.m_Doc = m_R.ReadSpan();
            v.m_Wraps = m_R.ReadBool();
            ReadTargetPreds(v.m_TargetConditions);
            v.m_Inactive = m_R.ReadBool();
            ReadUserAnns(v.m_UserAnnotations);
            if (m_R.ReadBool())
            {
                v.m_Discriminant = ReadSharedExpr();
            }
            v.m_HasDiscriminant = m_R.ReadBool();
            v.m_DiscriminantValue = m_R.ReadWide();
            if (m_R.m_Failed)
            {
                return;
            }
        }
        ReadBuiltinAnns(en.m_Annotations);
        ReadUserAnns(en.m_UserAnnotations);
        ReadGenericParams(en.m_Generics);
        const size_t k_Wfn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        en.m_WrittenFields.resize(k_Wfn);
        for (size_t j = 0; j < k_Wfn; ++j)
        {
            const size_t k_Tn = m_R.Count(k_AstCodecMaxVecItems, 3);
            if (m_R.m_Failed)
            {
                return;
            }
            en.m_WrittenFields[j].resize(k_Tn);
            for (size_t k = 0; k < k_Tn; ++k)
            {
                ReadType(en.m_WrittenFields[j][k]);
            }
        }
        ReadTargetPreds(en.m_TargetConditions);
        const uint16_t k_Eflags = m_R.ReadU16();
        en.m_RefEnum = (k_Eflags & (1u << 0u)) != 0;
        en.m_Linear = (k_Eflags & (1u << 1u)) != 0;
        en.m_Poisoned = (k_Eflags & (1u << 2u)) != 0;
        en.m_Placeholder = (k_Eflags & (1u << 3u)) != 0;
        en.m_UnsafeShare = (k_Eflags & (1u << 4u)) != 0;
        en.m_UnsafeTransfer = (k_Eflags & (1u << 5u)) != 0;
        en.m_UnsafeReloadSafe = (k_Eflags & (1u << 6u)) != 0;
        const bool k_HasColonSingle = (k_Eflags & (1u << 13u)) != 0;
        en.m_Doc = m_R.ReadSpan();
        const size_t k_Shn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        en.m_ShareNeeds.resize(k_Shn);
        for (size_t j = 0; j < k_Shn; ++j)
        {
            en.m_ShareNeeds[j] = m_R.ReadU8();
        }
        const size_t k_Trn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        en.m_TransferNeeds.resize(k_Trn);
        for (size_t j = 0; j < k_Trn; ++j)
        {
            en.m_TransferNeeds[j] = m_R.ReadU8();
        }
        const size_t k_Rsn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        en.m_ReloadSafeNeeds.resize(k_Rsn);
        for (size_t j = 0; j < k_Rsn; ++j)
        {
            en.m_ReloadSafeNeeds[j] = m_R.ReadU8();
        }
        if (k_HasColonSingle)
        {
            Type colonSingle;
            ReadType(colonSingle);
            en.m_ColonSingleTarget = std::move(colonSingle);
            en.m_ColonSingleSpan = m_R.ReadSpan();
        }
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Gn = m_R.Count(k_AstCodecMaxVecItems, 12);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Globals.resize(k_Gn);
    for (size_t i = 0; i < k_Gn; ++i)
    {
        auto& g = m.m_Globals[i];
        g.m_Name = m_R.ReadString();
        g.m_Span = m_R.ReadSpan();
        ReadOptType(g.m_Annotation);
        g.m_Initializer = ReadOptExpr();
        ReadType(g.m_Type);
        g.m_LinkName = m_R.ReadString();
        ReadTargetPreds(g.m_TargetConditions);
        ReadBuiltinAnns(g.m_Annotations);
        ReadUserAnns(g.m_UserAnnotations);
        g.m_MetaAnnotationTargets = m_R.ReadU8();
        g.m_Doc = m_R.ReadSpan();
        const uint8_t k_Gflags = m_R.ReadU8();
        g.m_MutableBinding = (k_Gflags & (1u << 0u)) != 0;
        g.m_PublicSymbol = (k_Gflags & (1u << 1u)) != 0;
        g.m_CExtern = (k_Gflags & (1u << 2u)) != 0;
        g.m_Dllimport = (k_Gflags & (1u << 3u)) != 0;
        g.m_Poisoned = (k_Gflags & (1u << 4u)) != 0;
        g.m_IsStatic = (k_Gflags & (1u << 5u)) != 0;
        g.m_Writable = (k_Gflags & (1u << 6u)) != 0;
        g.m_PerThread = (k_Gflags & (1u << 7u)) != 0;
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Ifn = m_R.Count(k_AstCodecMaxVecItems, 12);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Interfaces.resize(k_Ifn);
    for (size_t i = 0; i < k_Ifn; ++i)
    {
        auto& iface = m.m_Interfaces[i];
        iface.m_Name = m_R.ReadString();
        iface.m_ModuleName = m_R.ReadString();
        iface.m_Span = m_R.ReadSpan();
        iface.m_PublicSymbol = m_R.ReadBool();
        ReadGenericParams(iface.m_Generics);
        const size_t k_Rqn = m_R.Count(k_AstCodecMaxVecItems, 16);
        if (m_R.m_Failed)
        {
            return;
        }
        iface.m_Requirements.resize(k_Rqn);
        for (size_t j = 0; j < k_Rqn; ++j)
        {
            ReadFunction(iface.m_Requirements[j]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        const size_t k_Atn = m_R.Count(k_AstCodecMaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        iface.m_Types.resize(k_Atn);
        for (size_t j = 0; j < k_Atn; ++j)
        {
            ReadAssocType(iface.m_Types[j]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        const size_t k_Acn = m_R.Count(k_AstCodecMaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        iface.m_Constants.resize(k_Acn);
        for (size_t j = 0; j < k_Acn; ++j)
        {
            auto& ac = iface.m_Constants[j];
            ac.m_Name = m_R.ReadString();
            ReadType(ac.m_Type);
            ac.m_Span = m_R.ReadSpan();
            ac.m_Doc = m_R.ReadSpan();
            if (m_R.ReadBool())
            {
                const uint64_t k_H = m_R.ReadVarUint();
                if (m_R.m_Failed || k_H > m_R.m_SourceSize)
                {
                    m_R.Fail();
                    return;
                }
                ac.m_Head = static_cast<size_t>(k_H);
            }
            else
            {
                ac.m_Head = std::string::npos;
            }
            ReadOptType(ac.m_Resolved);
        }
        ReadTargetPreds(iface.m_TargetConditions);
        iface.m_Poisoned = m_R.ReadBool();
        iface.m_Placeholder = m_R.ReadBool();
        const uint8_t k_IfaceFlags = m_R.ReadU8();
        if (m_R.m_Failed || (static_cast<unsigned>(k_IfaceFlags) & ~3u) != 0u)
        {
            m_R.Fail();
            return;
        }
        iface.m_UnsafeInterface = (k_IfaceFlags & 1u) != 0;
        const bool k_HasParents = (k_IfaceFlags & 2u) != 0;
        iface.m_Doc = m_R.ReadSpan();
        ReadBuiltinAnns(iface.m_Annotations);
        if (m_R.m_Failed)
        {
            return;
        }
        if (k_HasParents)
        {
            const size_t k_Pn = m_R.Count(k_AstCodecMaxVecItems, 4);
            if (m_R.m_Failed)
            {
                return;
            }
            iface.m_Parents.resize(k_Pn);
            for (size_t j = 0; j < k_Pn; ++j)
            {
                ReadType(iface.m_Parents[j].m_Type);
                iface.m_Parents[j].m_Span = m_R.ReadSpan();
                if (m_R.m_Failed)
                {
                    return;
                }
            }
        }
    }
    const size_t k_Son = m_R.Count(k_AstCodecMaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_StdOnly.resize(k_Son);
    for (size_t i = 0; i < k_Son; ++i)
    {
        m.m_StdOnly[i].first = m_R.ReadString();
        m.m_StdOnly[i].second = m_R.ReadSpan();
    }
    const size_t k_Pon = m_R.Count(k_AstCodecMaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_PkgOnly.resize(k_Pon);
    for (size_t i = 0; i < k_Pon; ++i)
    {
        m.m_PkgOnly[i].first = m_R.ReadString();
        m.m_PkgOnly[i].second = m_R.ReadSpan();
    }
    const size_t k_Cdn = m_R.Count(k_AstCodecMaxVecItems, 12);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Conformances.resize(k_Cdn);
    for (size_t i = 0; i < k_Cdn; ++i)
    {
        auto& cd = m.m_Conformances[i];
        ReadType(cd.m_InterfaceType);
        ReadType(cd.m_Target);
        cd.m_Span = m_R.ReadSpan();
        cd.m_InterfaceSpan = m_R.ReadSpan();
        cd.m_TargetSpan = m_R.ReadSpan();
        cd.m_StatementSpan = m_R.ReadSpan();
        cd.m_UnsafeMarker = m_R.ReadBool();
        cd.m_Negated = m_R.ReadBool();
        cd.m_Statement = m_R.ReadBool();
        ReadTargetPreds(cd.m_TargetConditions);
        ReadGenericParams(cd.m_StatementGenerics);
        cd.m_Doc = m_R.ReadSpan();
        ReadOptType(cd.m_ResolvedTarget);
        if (m_R.ReadBool())
        {
            cd.m_StatementRecord = static_cast<size_t>(m_R.ReadVarUint());
        }
        if (m_R.ReadBool())
        {
            cd.m_Owner = static_cast<size_t>(m_R.ReadVarUint());
        }
        cd.m_OwnerEnumeration = m_R.ReadBool();
        const uint8_t k_CdFlags = m_R.ReadU8();
        if (m_R.m_Failed || (static_cast<unsigned>(k_CdFlags) & ~3u) != 0u)
        {
            m_R.Fail();
            return;
        }
        cd.m_Poisoned = (k_CdFlags & 1u) != 0;
        if ((k_CdFlags & 2u) != 0)
        {
            cd.m_DelegateField = m_R.ReadString();
            cd.m_DelegateSpan = m_R.ReadSpan();
        }
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Adn = m_R.Count(k_AstCodecMaxVecItems, 10);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_AssociatedDefinitions.resize(k_Adn);
    for (size_t i = 0; i < k_Adn; ++i)
    {
        auto& ad = m.m_AssociatedDefinitions[i];
        ReadType(ad.m_Owner);
        ReadOptType(ad.m_Interface);
        ad.m_Name = m_R.ReadString();
        ReadType(ad.m_Type);
        ad.m_Span = m_R.ReadSpan();
        ReadTargetPreds(ad.m_TargetConditions);
        ReadOptType(ad.m_Resolved);
        ad.m_Statement = m_R.ReadBool();
        ad.m_Poisoned = m_R.ReadBool();
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Eon = m_R.Count(k_AstCodecMaxVecItems, 5);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_ExplicitOwnerArgs.resize(k_Eon);
    for (size_t i = 0; i < k_Eon; ++i)
    {
        auto& eo = m.m_ExplicitOwnerArgs[i];
        eo.m_Owner = m_R.ReadString();
        eo.m_Suggestion = m_R.ReadString();
        eo.m_Span = m_R.ReadSpan();
        const size_t k_Rpn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        eo.m_Respell.resize(k_Rpn);
        for (size_t j = 0; j < k_Rpn; ++j)
        {
            eo.m_Respell[j] = m_R.ReadString();
        }
    }
    const size_t k_San = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_StaticAsserts.resize(k_San);
    for (size_t i = 0; i < k_San; ++i)
    {
        m.m_StaticAsserts[i].m_Expr = ReadOptExpr();
        m.m_StaticAsserts[i].m_Span = m_R.ReadSpan();
        ReadTargetPreds(m.m_StaticAsserts[i].m_TargetConditions);
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Cin = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_ConditionInputs.resize(k_Cin);
    for (size_t i = 0; i < k_Cin; ++i)
    {
        m.m_ConditionInputs[i] = m_R.ReadString();
    }
    ReadTargetPreds(m.m_TargetConditions);

    const size_t k_Emn = m_R.Count(k_AstCodecMaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_Embeds.resize(k_Emn);
    for (size_t i = 0; i < k_Emn; ++i)
    {
        const uint64_t k_Start = m_R.ReadVarUint();
        if (m_R.m_Failed || k_Start > m_R.m_SourceSize)
        {
            m_R.Fail();
            return;
        }
        m.m_Embeds[i].m_Start = static_cast<size_t>(k_Start);
        if (m_R.ReadBool())
        {
            const uint64_t k_Id = m_R.ReadVarUint();
            if (m_R.m_Failed || k_Id >= m_R.m_ExprById.size())
            {
                m_R.Fail();
                return;
            }
            m.m_Embeds[i].m_Node = m_R.m_ExprById[static_cast<size_t>(k_Id)];
        }
        else
        {
            m.m_Embeds[i].m_Node = nullptr;
        }
    }

    const size_t k_Cbn = m_R.Count(k_AstCodecMaxVecItems, 5);
    if (m_R.m_Failed)
    {
        return;
    }
    m.m_ConditionBlocks.resize(k_Cbn);
    for (size_t i = 0; i < k_Cbn; ++i)
    {
        auto& cb = m.m_ConditionBlocks[i];
        ReadTargetPreds(cb.m_Conditions);
        const uint64_t k_Start = m_R.ReadVarUint();
        if (m_R.m_Failed || k_Start > m_R.m_SourceSize)
        {
            m_R.Fail();
            return;
        }
        cb.m_Start = static_cast<size_t>(k_Start);
        if (m_R.ReadBool())
        {
            const uint64_t k_Id = m_R.ReadVarUint();
            if (m_R.m_Failed || k_Id >= m_R.m_StmtById.size())
            {
                m_R.Fail();
                return;
            }
            cb.m_Block = m_R.m_StmtById[static_cast<size_t>(k_Id)];
        }
        if (m_R.ReadBool())
        {
            const uint64_t k_Id = m_R.ReadVarUint();
            if (m_R.m_Failed || k_Id >= m_R.m_ExprById.size())
            {
                m_R.Fail();
                return;
            }
            cb.m_Match = m_R.m_ExprById[static_cast<size_t>(k_Id)];
        }
        if (m_R.ReadBool())
        {
            const uint64_t k_Id = m_R.ReadVarUint();
            if (m_R.m_Failed || k_Id >= m_R.m_ArmById.size())
            {
                m_R.Fail();
                return;
            }
            cb.m_Arm = m_R.m_ArmById[static_cast<size_t>(k_Id)];
        }
    }
}

} // namespace Agni::SyntaxCodecInternal
