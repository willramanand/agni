#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <string>

#include "model/Declarations.hpp"
#include "model/Module.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstEncoder::WriteField(const Field& f)
{
    m_W.WriteString(f.m_Name);
    WriteType(f.m_Type);
    m_W.WriteSpan(f.m_Span);
    m_W.WriteBool(f.m_PublicSymbol);
    m_W.WriteBool(f.m_PackageOnly);
    m_W.WriteSpan(f.m_Doc);
    WriteBuiltinAnns(f.m_Annotations);
    WriteUserAnns(f.m_UserAnnotations);
    m_W.WriteBool(f.m_HasDefault);
}

void AstEncoder::WriteAssocType(const AssociatedType& at)
{
    m_W.WriteString(at.m_Name);
    WriteOptType(at.m_Type);
    m_W.WriteSpan(at.m_Span);
    WriteOptType(at.m_Resolved);
    m_W.WriteBool(at.m_Ref);
    m_W.WriteSpan(at.m_Doc);
    m_W.WriteBool(at.m_Head != std::string::npos);
    if (at.m_Head != std::string::npos)
    {
        m_W.WriteVarUint(at.m_Head);
    }
    WriteGenericParams(at.m_Bound);
    m_W.WriteBool(at.m_BoundResolved);
}

void AstEncoder::WriteModule(const Module& m)
{
    m_W.WriteString(m.m_Name);
    m_W.WriteSpan(m.m_DeclaredStdRoot);
    m_W.WriteSpan(m.m_Doc);
    m_W.WriteBool(m.m_Inactive);

    m_W.VecSize(m.m_Functions.size());
    for (const auto& f : m.m_Functions)
    {
        WriteFunction(f);
    }
    m_W.VecSize(m.m_Constants.size());
    for (const auto& c : m.m_Constants)
    {
        m_W.WriteString(c.m_Name);
        m_W.WriteString(c.m_LinkName);
        WriteType(c.m_Type);
        WriteOptExpr(c.m_Expr.Get());
        m_W.WriteSpan(c.m_Span);
        m_W.WriteBool(c.m_PublicSymbol);
        m_W.WriteVarInt(c.m_Symbol);
        WriteTargetPreds(c.m_TargetConditions);
        m_W.WriteBool(c.m_Poisoned);
        m_W.WriteBool(c.m_Placeholder);
        m_W.WriteBool(c.m_Late);
        m_W.WriteSpan(c.m_Doc);
    }
    m_W.VecSize(m.m_Aliases.size());
    for (const auto& a : m.m_Aliases)
    {
        m_W.WriteString(a.m_Name);
        WriteType(a.m_Target);
        m_W.WriteSpan(a.m_Span);
        m_W.WriteBool(a.m_PublicSymbol);
        WriteTargetPreds(a.m_TargetConditions);
        WriteGenericParams(a.m_Generics);
        WriteOptType(a.m_Resolved);
        m_W.WriteBool(a.m_Active);
        m_W.WriteVarUint(a.m_Level);
        m_W.WriteVarUint(a.m_Depth);
        m_W.WriteVarUint(a.m_ResultPositions);
        m_W.WriteBool(a.m_Poisoned);
        m_W.WriteBool(a.m_Placeholder);
        m_W.WriteSpan(a.m_Doc);
    }
    m_W.VecSize(m.m_Imports.size());
    for (const auto& im : m.m_Imports)
    {
        m_W.WriteString(im.m_Path);
        m_W.WriteString(im.m_Alias);
        m_W.WriteSpan(im.m_Span);
        WriteTargetPreds(im.m_TargetConditions);
        m_W.WriteBool(im.m_PublicSymbol);
        m_W.WriteString(im.m_CHeader);
    }
    m_W.VecSize(m.m_Structures.size());
    for (const auto& st : m.m_Structures)
    {
        m_W.WriteSpan(st.m_Span);
        m_W.WriteSpan(st.m_Doc);
        m_W.VecSize(st.m_Fields.size());
        for (const auto& fld : st.m_Fields)
        {
            WriteField(fld);
        }
        WriteGenericParams(st.m_Generics);
        m_W.VecSize(st.m_WrittenFields.size());
        for (const auto& wf : st.m_WrittenFields)
        {
            WriteType(wf);
        }
        m_W.VecSize(st.m_InstanceArgs.size());
        for (const auto& ia : st.m_InstanceArgs)
        {
            WriteType(ia);
        }
        WriteTargetPreds(st.m_TargetConditions);
        WriteBuiltinAnns(st.m_Annotations);
        WriteUserAnns(st.m_UserAnnotations);
        m_W.WriteU8(st.m_MetaAnnotationTargets);
        m_W.VecSize(st.m_CEnumMembers.size());
        for (const auto& cm : st.m_CEnumMembers)
        {
            m_W.WriteString(cm.m_Name);
            m_W.WriteString(cm.m_Value);
            m_W.WriteSpan(cm.m_Span);
        }
        m_W.VecSize(st.m_LinearConsumers.size());
        for (const auto& lc : st.m_LinearConsumers)
        {
            m_W.WriteString(lc);
        }
        m_W.WriteString(st.m_Name);
        m_W.WriteString(st.m_ModuleName);
        WriteType(st.m_Type);
        uint32_t sflags = 0;
        const auto k_Sbit = [&](unsigned bit, bool v)
        {
            if (v)
            {
                sflags |= (uint32_t{1} << bit);
            }
        };
        k_Sbit(0, st.m_PublicSymbol);
        k_Sbit(1, st.m_RootMade);
        k_Sbit(2, st.m_NonRootUsed);
        k_Sbit(3, st.m_Poisoned);
        k_Sbit(4, st.m_Placeholder);
        k_Sbit(5, st.m_CLayout);
        k_Sbit(6, st.m_Reflect);
        k_Sbit(7, st.m_CUnion);
        k_Sbit(8, st.m_RefStruct);
        k_Sbit(9, st.m_Tuple);
        k_Sbit(10, st.m_Linear);
        k_Sbit(11, st.m_ClosureMutable);
        k_Sbit(12, st.m_ClosureOnce);
        k_Sbit(13, st.m_Distinct);
        k_Sbit(14, st.m_CEnum);
        k_Sbit(15, st.m_COpaque);
        k_Sbit(16, st.m_UnsafeShare);
        k_Sbit(17, st.m_UnsafeTransfer);
        k_Sbit(18, st.m_UnsafeReloadSafe);
        m_W.WriteU32(sflags);
        m_W.VecSize(st.m_ShareNeeds.size());
        for (const uint8_t k_X : st.m_ShareNeeds)
        {
            m_W.WriteU8(k_X);
        }
        m_W.VecSize(st.m_TransferNeeds.size());
        for (const uint8_t k_X : st.m_TransferNeeds)
        {
            m_W.WriteU8(k_X);
        }
        m_W.VecSize(st.m_ReloadSafeNeeds.size());
        for (const uint8_t k_X : st.m_ReloadSafeNeeds)
        {
            m_W.WriteU8(k_X);
        }
    }
    m_W.VecSize(m.m_Enumerations.size());
    for (const auto& en : m.m_Enumerations)
    {
        m_W.WriteString(en.m_Name);
        m_W.WriteString(en.m_ModuleName);
        WriteType(en.m_Type);
        m_W.WriteSpan(en.m_Span);
        m_W.WriteBool(en.m_PublicSymbol);
        WriteOptType(en.m_ReprType);
        m_W.WriteSpan(en.m_ReprSpan);
        m_W.VecSize(en.m_Variants.size());
        for (const auto& v : en.m_Variants)
        {
            m_W.WriteString(v.m_Name);
            m_W.WriteSpan(v.m_Span);
            m_W.VecSize(v.m_Fields.size());
            for (const auto& fld : v.m_Fields)
            {
                WriteField(fld);
            }
            m_W.WriteSpan(v.m_Doc);
            m_W.WriteBool(v.m_Wraps);
            WriteTargetPreds(v.m_TargetConditions);
            m_W.WriteBool(v.m_Inactive);
            WriteUserAnns(v.m_UserAnnotations);
            WriteOptExpr(v.m_Discriminant.get());
            m_W.WriteBool(v.m_HasDiscriminant);
            m_W.WriteWide(v.m_DiscriminantValue);
        }
        WriteBuiltinAnns(en.m_Annotations);
        WriteUserAnns(en.m_UserAnnotations);
        WriteGenericParams(en.m_Generics);
        m_W.VecSize(en.m_WrittenFields.size());
        for (const auto& wf : en.m_WrittenFields)
        {
            m_W.VecSize(wf.size());
            for (const auto& t : wf)
            {
                WriteType(t);
            }
        }
        WriteTargetPreds(en.m_TargetConditions);
        uint16_t eflags = 0;
        if (en.m_RefEnum)
        {
            eflags |= (1u << 0u);
        }
        if (en.m_Linear)
        {
            eflags |= (1u << 1u);
        }
        if (en.m_Poisoned)
        {
            eflags |= (1u << 2u);
        }
        if (en.m_Placeholder)
        {
            eflags |= (1u << 3u);
        }
        if (en.m_UnsafeShare)
        {
            eflags |= (1u << 4u);
        }
        if (en.m_UnsafeTransfer)
        {
            eflags |= (1u << 5u);
        }
        if (en.m_UnsafeReloadSafe)
        {
            eflags |= (1u << 6u);
        }
        if (en.m_ColonSingleTarget.HasValue())
        {
            eflags |= (1u << 13u);
        }
        m_W.WriteU16(eflags);
        m_W.WriteSpan(en.m_Doc);
        m_W.VecSize(en.m_ShareNeeds.size());
        for (const uint8_t k_X : en.m_ShareNeeds)
        {
            m_W.WriteU8(k_X);
        }
        m_W.VecSize(en.m_TransferNeeds.size());
        for (const uint8_t k_X : en.m_TransferNeeds)
        {
            m_W.WriteU8(k_X);
        }
        m_W.VecSize(en.m_ReloadSafeNeeds.size());
        for (const uint8_t k_X : en.m_ReloadSafeNeeds)
        {
            m_W.WriteU8(k_X);
        }
        if (en.m_ColonSingleTarget.HasValue())
        {
            WriteType(*en.m_ColonSingleTarget);
            m_W.WriteSpan(en.m_ColonSingleSpan);
        }
    }
    m_W.VecSize(m.m_Globals.size());
    for (const auto& g : m.m_Globals)
    {
        m_W.WriteString(g.m_Name);
        m_W.WriteSpan(g.m_Span);
        WriteOptType(g.m_Annotation);
        WriteOptExpr(g.m_Initializer.Get());
        WriteType(g.m_Type);
        m_W.WriteString(g.m_LinkName);
        WriteTargetPreds(g.m_TargetConditions);
        WriteBuiltinAnns(g.m_Annotations);
        WriteUserAnns(g.m_UserAnnotations);
        m_W.WriteU8(g.m_MetaAnnotationTargets);
        m_W.WriteSpan(g.m_Doc);
        uint8_t gflags = 0;
        if (g.m_MutableBinding)
        {
            gflags |= (1u << 0u);
        }
        if (g.m_PublicSymbol)
        {
            gflags |= (1u << 1u);
        }
        if (g.m_CExtern)
        {
            gflags |= (1u << 2u);
        }
        if (g.m_Dllimport)
        {
            gflags |= (1u << 3u);
        }
        if (g.m_Poisoned)
        {
            gflags |= (1u << 4u);
        }
        if (g.m_IsStatic)
        {
            gflags |= (1u << 5u);
        }
        if (g.m_Writable)
        {
            gflags |= (1u << 6u);
        }
        if (g.m_PerThread)
        {
            gflags |= (1u << 7u);
        }
        m_W.WriteU8(gflags);
    }
    m_W.VecSize(m.m_Interfaces.size());
    for (const auto& iface : m.m_Interfaces)
    {
        m_W.WriteString(iface.m_Name);
        m_W.WriteString(iface.m_ModuleName);
        m_W.WriteSpan(iface.m_Span);
        m_W.WriteBool(iface.m_PublicSymbol);
        WriteGenericParams(iface.m_Generics);
        m_W.VecSize(iface.m_Requirements.size());
        for (const auto& req : iface.m_Requirements)
        {
            WriteFunction(req);
        }
        m_W.VecSize(iface.m_Types.size());
        for (const auto& at : iface.m_Types)
        {
            WriteAssocType(at);
        }
        m_W.VecSize(iface.m_Constants.size());
        for (const auto& ac : iface.m_Constants)
        {
            m_W.WriteString(ac.m_Name);
            WriteType(ac.m_Type);
            m_W.WriteSpan(ac.m_Span);
            m_W.WriteSpan(ac.m_Doc);
            m_W.WriteBool(ac.m_Head != std::string::npos);
            if (ac.m_Head != std::string::npos)
            {
                m_W.WriteVarUint(ac.m_Head);
            }
            WriteOptType(ac.m_Resolved);
        }
        WriteTargetPreds(iface.m_TargetConditions);
        m_W.WriteBool(iface.m_Poisoned);
        m_W.WriteBool(iface.m_Placeholder);
        const uint8_t k_IfaceFlags =
            static_cast<uint8_t>((iface.m_UnsafeInterface ? 1u : 0u) | (!iface.m_Parents.empty() ? 2u : 0u));
        m_W.WriteU8(k_IfaceFlags);
        m_W.WriteSpan(iface.m_Doc);
        WriteBuiltinAnns(iface.m_Annotations);
        if (!iface.m_Parents.empty())
        {
            m_W.VecSize(iface.m_Parents.size());
            for (const auto& parent : iface.m_Parents)
            {
                WriteType(parent.m_Type);
                m_W.WriteSpan(parent.m_Span);
            }
        }
    }
    m_W.VecSize(m.m_StdOnly.size());
    for (const auto& pr : m.m_StdOnly)
    {
        m_W.WriteString(pr.first);
        m_W.WriteSpan(pr.second);
    }
    m_W.VecSize(m.m_PkgOnly.size());
    for (const auto& pr : m.m_PkgOnly)
    {
        m_W.WriteString(pr.first);
        m_W.WriteSpan(pr.second);
    }
    m_W.VecSize(m.m_Conformances.size());
    for (const auto& cd : m.m_Conformances)
    {
        WriteType(cd.m_InterfaceType);
        WriteType(cd.m_Target);
        m_W.WriteSpan(cd.m_Span);
        m_W.WriteSpan(cd.m_InterfaceSpan);
        m_W.WriteSpan(cd.m_TargetSpan);
        m_W.WriteSpan(cd.m_StatementSpan);
        m_W.WriteBool(cd.m_UnsafeMarker);
        m_W.WriteBool(cd.m_Negated);
        m_W.WriteBool(cd.m_Statement);
        WriteTargetPreds(cd.m_TargetConditions);
        WriteGenericParams(cd.m_StatementGenerics);
        m_W.WriteSpan(cd.m_Doc);
        WriteOptType(cd.m_ResolvedTarget);
        m_W.WriteBool(cd.m_StatementRecord.has_value());
        if (cd.m_StatementRecord)
        {
            m_W.WriteVarUint(*cd.m_StatementRecord);
        }
        m_W.WriteBool(cd.m_Owner.has_value());
        if (cd.m_Owner)
        {
            m_W.WriteVarUint(*cd.m_Owner);
        }
        m_W.WriteBool(cd.m_OwnerEnumeration);
        const uint8_t k_CdFlags =
            static_cast<uint8_t>((cd.m_Poisoned ? 1u : 0u) | (!cd.m_DelegateField.empty() ? 2u : 0u));
        m_W.WriteU8(k_CdFlags);
        if (!cd.m_DelegateField.empty())
        {
            m_W.WriteString(cd.m_DelegateField);
            m_W.WriteSpan(cd.m_DelegateSpan);
        }
    }
    m_W.VecSize(m.m_AssociatedDefinitions.size());
    for (const auto& ad : m.m_AssociatedDefinitions)
    {
        WriteType(ad.m_Owner);
        WriteOptType(ad.m_Interface);
        m_W.WriteString(ad.m_Name);
        WriteType(ad.m_Type);
        m_W.WriteSpan(ad.m_Span);
        WriteTargetPreds(ad.m_TargetConditions);
        WriteOptType(ad.m_Resolved);
        m_W.WriteBool(ad.m_Statement);
        m_W.WriteBool(ad.m_Poisoned);
    }
    m_W.VecSize(m.m_ExplicitOwnerArgs.size());
    for (const auto& eo : m.m_ExplicitOwnerArgs)
    {
        m_W.WriteString(eo.m_Owner);
        m_W.WriteString(eo.m_Suggestion);
        m_W.WriteSpan(eo.m_Span);
        m_W.VecSize(eo.m_Respell.size());
        for (const auto& r : eo.m_Respell)
        {
            m_W.WriteString(r);
        }
    }
    m_W.VecSize(m.m_StaticAsserts.size());
    for (const auto& sa : m.m_StaticAsserts)
    {
        WriteOptExpr(sa.m_Expr.Get());
        m_W.WriteSpan(sa.m_Span);
        WriteTargetPreds(sa.m_TargetConditions);
    }
    m_W.VecSize(m.m_ConditionInputs.size());
    for (const auto& ci : m.m_ConditionInputs)
    {
        m_W.WriteString(ci);
    }
    WriteTargetPreds(m.m_TargetConditions);

    // Node pointer fixups (`embeds` and `condition_blocks`).
    m_W.VecSize(m.m_Embeds.size());
    for (const auto& em : m.m_Embeds)
    {
        m_W.WriteVarUint(em.m_Start);
        m_W.WriteBool(em.m_Node != nullptr);
        if (em.m_Node)
        {
            const auto k_It = m_W.m_ExprIds.find(em.m_Node);
            if (k_It == m_W.m_ExprIds.end())
            {
                m_W.Fail();
                return;
            }
            m_W.WriteVarUint(k_It->second);
        }
    }
    m_W.VecSize(m.m_ConditionBlocks.size());
    for (const auto& cb : m.m_ConditionBlocks)
    {
        WriteTargetPreds(cb.m_Conditions);
        m_W.WriteVarUint(cb.m_Start);
        m_W.WriteBool(cb.m_Block != nullptr);
        if (cb.m_Block)
        {
            const auto k_It = m_W.m_StmtIds.find(cb.m_Block);
            if (k_It == m_W.m_StmtIds.end())
            {
                m_W.Fail();
                return;
            }
            m_W.WriteVarUint(k_It->second);
        }
        m_W.WriteBool(cb.m_Match != nullptr);
        if (cb.m_Match)
        {
            const auto k_It = m_W.m_ExprIds.find(cb.m_Match);
            if (k_It == m_W.m_ExprIds.end())
            {
                m_W.Fail();
                return;
            }
            m_W.WriteVarUint(k_It->second);
        }
        m_W.WriteBool(cb.m_Arm != nullptr);
        if (cb.m_Arm)
        {
            const auto k_It = m_W.m_ArmIds.find(cb.m_Arm);
            if (k_It == m_W.m_ArmIds.end())
            {
                m_W.Fail();
                return;
            }
            m_W.WriteVarUint(k_It->second);
        }
    }
}

} // namespace Agni::SyntaxCodecInternal
