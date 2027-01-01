#include "cache/snapshot/ModelWriter.hpp"

#include <cstdint>
#include <string>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"

namespace Agni::SnapshotInternal
{

void AstWriter::Touch(const std::string& mod)
{
    if (m_TouchedModules && !mod.empty())
    {
        m_TouchedModules->insert(mod);
    }
}

void AstWriter::WriteUnitRef(const Unit* u)
{
    if (!u)
    {
        m_W.WriteString("");
        return;
    }
    const auto k_It = m_Ptrs.m_UnitToMod.find(u);
    if (k_It == m_Ptrs.m_UnitToMod.end())
    {
        Fail("missing_unit:" + u->m_Module.m_Name);
        m_W.WriteString("");
        return;
    }
    Touch(k_It->second);
    m_W.WriteString(k_It->second);
}

void AstWriter::WriteModRef(const Module* m)
{
    if (!m)
    {
        m_W.WriteString("");
        return;
    }
    const auto k_It = m_Ptrs.m_ModToName.find(m);
    if (k_It == m_Ptrs.m_ModToName.end())
    {
        Fail("missing_mod:" + m->m_Name);
        m_W.WriteString("");
        return;
    }
    Touch(k_It->second);
    m_W.WriteString(k_It->second);
}

void AstWriter::WriteIfaceRef(const Interface* iface)
{
    if (!iface)
    {
        m_W.WriteU8(0);
        return;
    }
    const auto k_It = m_Ptrs.m_IfaceToRef.find(iface);
    if (k_It == m_Ptrs.m_IfaceToRef.end())
    {
        Fail("missing_iface:" + iface->m_ModuleName + "." + iface->m_Name);
        m_W.WriteU8(0);
        return;
    }
    Touch(k_It->second.m_ModuleName);
    m_W.WriteU8(1);
    m_W.WriteString(k_It->second.m_ModuleName);
    m_W.WriteVarUint(k_It->second.m_IfaceIdx);
    m_W.WriteString(k_It->second.m_Name);
}

void AstWriter::WriteFnRef(const Function* fn)
{
    if (!fn)
    {
        m_W.WriteU8(0);
        return;
    }
    const auto k_It = m_Ptrs.m_FnToRef.find(fn);
    if (k_It == m_Ptrs.m_FnToRef.end())
    {
        Fail("missing_fn:" + fn->m_Name);
        m_W.WriteU8(0);
        return;
    }
    Touch(k_It->second.m_ModuleName);
    m_W.WriteU8(k_It->second.m_Kind);
    m_W.WriteString(k_It->second.m_ModuleName);
    m_W.WriteVarUint(k_It->second.m_FnIdx);
    m_W.WriteString(k_It->second.m_Name);
}

void AstWriter::WriteStructRef(const Structure* st)
{
    if (!st)
    {
        m_W.WriteU8(0);
        return;
    }
    const auto k_It = m_Ptrs.m_StructToRef.find(st);
    if (k_It == m_Ptrs.m_StructToRef.end())
    {
        if (const auto k_Env = m_Ptrs.m_ClosureEnvToMod.find(st); k_Env != m_Ptrs.m_ClosureEnvToMod.end())
        {
            Touch(k_Env->second);
            m_W.WriteU8(2);
            m_W.WriteString(k_Env->second);
            m_W.WriteString(st->m_Type.m_Name.Str());
            return;
        }
        Fail("missing_struct:" + st->m_Type.m_Name.Str());
        m_W.WriteU8(0);
        return;
    }
    Touch(k_It->second.m_ModuleName);
    m_W.WriteU8(1);
    m_W.WriteString(k_It->second.m_ModuleName);
    m_W.WriteVarUint(k_It->second.m_StructIdx);
    m_W.WriteString(k_It->second.m_Name);
}

void AstWriter::WriteEnumRef(const Enumeration* en)
{
    if (!en)
    {
        m_W.WriteU8(0);
        return;
    }
    const auto k_It = m_Ptrs.m_EnumToRef.find(en);
    if (k_It == m_Ptrs.m_EnumToRef.end())
    {
        Fail("missing_enum:" + en->m_Type.m_Name.Str());
        m_W.WriteU8(0);
        return;
    }
    Touch(k_It->second.m_ModuleName);
    m_W.WriteU8(1);
    m_W.WriteString(k_It->second.m_ModuleName);
    m_W.WriteVarUint(k_It->second.m_EnumIdx);
    m_W.WriteString(k_It->second.m_Name);
}

void AstWriter::WriteConstRef(const Constant* c)
{
    if (!c)
    {
        m_W.WriteU8(0);
        return;
    }
    const auto k_It = m_Ptrs.m_ConstToRef.find(c);
    if (k_It == m_Ptrs.m_ConstToRef.end())
    {
        Fail("missing_const:" + c->m_Name);
        m_W.WriteU8(0);
        return;
    }
    Touch(k_It->second.m_ModuleName);
    m_W.WriteU8(1);
    m_W.WriteString(k_It->second.m_ModuleName);
    m_W.WriteVarUint(k_It->second.m_ConstIdx);
    m_W.WriteString(k_It->second.m_Name);
}

void AstWriter::WriteUnitBlob(const Unit& u, bool allowBypassedHops)
{
    const auto& m = u.m_Module;
    if (!m.m_Embeds.empty() || (!allowBypassedHops && !u.m_Embedded.empty()) || !m.m_ConditionBlocks.empty())
    {
        Fail("embeds_or_cond_blocks");
        return;
    }
    m_W.WriteString(m.m_Name);
    m_W.WriteSpan(m.m_Doc);
    m_W.WriteBool(m.m_Inactive);
    WriteTargetPreds(m.m_TargetConditions);
    m_W.WriteVarUint(m.m_ConditionInputs.size());
    for (const auto& ci : m.m_ConditionInputs)
    {
        m_W.WriteString(ci);
    }
    m_W.WriteVarUint(u.m_InactiveSpans.size());
    for (const auto& sp : u.m_InactiveSpans)
    {
        m_W.WriteSpan(sp);
    }
    m_W.WriteVarUint(u.m_ImplicitImportUses.size());
    for (const Module* im : u.m_ImplicitImportUses)
    {
        WriteModRef(im);
    }

    // Imports
    m_W.WriteVarUint(m.m_Imports.size());
    for (const auto& imp : m.m_Imports)
    {
        m_W.WriteString(imp.m_Path);
        m_W.WriteString(imp.m_Alias);
        m_W.WriteSpan(imp.m_Span);
        WriteTargetPreds(imp.m_TargetConditions);
        m_W.WriteBool(imp.m_PublicSymbol);
    }

    // Visibility sets
    m_W.WriteVarUint(m.m_StdOnly.size());
    for (const auto& [k_K, k_Sp] : m.m_StdOnly)
    {
        m_W.WriteString(k_K);
        m_W.WriteSpan(k_Sp);
    }
    m_W.WriteVarUint(m.m_PkgOnly.size());
    for (const auto& [k_K, k_Sp] : m.m_PkgOnly)
    {
        m_W.WriteString(k_K);
        m_W.WriteSpan(k_Sp);
    }

    // Structures, Enumerations, Interfaces, Functions, Synthesized Methods
    m_W.WriteVarUint(m.m_Structures.size());
    for (const auto& s : m.m_Structures)
    {
        WriteStructure(s, false);
    }

    m_W.WriteVarUint(m.m_Enumerations.size());
    for (const auto& e : m.m_Enumerations)
    {
        WriteEnumeration(e, false);
    }

    m_W.WriteVarUint(m.m_Interfaces.size());
    for (const auto& iface : m.m_Interfaces)
    {
        m_W.WriteString(iface.m_Name);
        m_W.WriteString(iface.m_ModuleName);
        m_W.WriteSpan(iface.m_Span);
        m_W.WriteBool(iface.m_PublicSymbol);
        WriteGenericParams(iface.m_Generics);
        m_W.WriteVarUint(iface.m_Requirements.size());
        for (const auto& req : iface.m_Requirements)
        {
            WriteFunction(req);
        }
        m_W.WriteVarUint(iface.m_Types.size());
        for (const auto& at : iface.m_Types)
        {
            WriteAssocType(at);
        }
        m_W.WriteVarUint(iface.m_Constants.size());
        for (const auto& ac : iface.m_Constants)
        {
            WriteAssocConst(ac);
        }
        WriteTargetPreds(iface.m_TargetConditions);
        m_W.WriteBool(iface.m_Poisoned);
        m_W.WriteBool(iface.m_Placeholder);
        const bool k_HasComposition = !iface.m_Parents.empty() || !iface.m_EffectiveSlots.empty();
        const uint8_t k_IfaceFlags =
            static_cast<uint8_t>((iface.m_UnsafeInterface ? 1u : 0u) | (k_HasComposition ? 2u : 0u));
        m_W.WriteU8(k_IfaceFlags);
        m_W.WriteSpan(iface.m_Doc);
        WriteBuiltinAnns(iface.m_Annotations);
        if (k_HasComposition)
        {
            m_W.WriteVarUint(iface.m_Parents.size());
            for (const auto& parent : iface.m_Parents)
            {
                WriteType(parent.m_Type);
                m_W.WriteSpan(parent.m_Span);
                WriteIfaceRef(parent.m_Resolved);
                m_W.WriteVarUint(parent.m_Args.size());
                for (const auto& arg : parent.m_Args)
                {
                    WriteType(arg);
                }
            }
            m_W.WriteVarUint(iface.m_EffectiveSlots.size());
            for (const auto& slot : iface.m_EffectiveSlots)
            {
                WriteIfaceRef(slot.m_Interface);
                m_W.WriteVarUint(slot.m_RequirementIndex);
                m_W.WriteVarUint(slot.m_Args.size());
                for (const auto& arg : slot.m_Args)
                {
                    WriteType(arg);
                }
            }
        }
    }

    m_W.WriteVarUint(m.m_Functions.size());
    for (const auto& f : m.m_Functions)
    {
        WriteFunction(f);
    }

    m_W.WriteVarUint(m.m_SynthesizedMethods.size());
    for (const auto& fp : m.m_SynthesizedMethods)
    {
        m_W.WriteBool(fp != nullptr);
        if (fp)
        {
            WriteFunction(*fp);
        }
    }

    // Constants
    m_W.WriteVarUint(m.m_Constants.size());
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

    // Aliases
    m_W.WriteVarUint(m.m_Aliases.size());
    for (const auto& al : m.m_Aliases)
    {
        m_W.WriteString(al.m_Name);
        WriteType(al.m_Target);
        m_W.WriteSpan(al.m_Span);
        m_W.WriteBool(al.m_PublicSymbol);
        WriteTargetPreds(al.m_TargetConditions);
        WriteGenericParams(al.m_Generics);
        WriteOptType(al.m_Resolved);
        m_W.WriteBool(al.m_Active);
        m_W.WriteVarUint(al.m_Level);
        m_W.WriteVarUint(al.m_Depth);
        m_W.WriteVarUint(al.m_ResultPositions);
        m_W.WriteBool(al.m_Poisoned);
        m_W.WriteBool(al.m_Placeholder);
        m_W.WriteSpan(al.m_Doc);
    }

    // Globals
    m_W.WriteVarUint(m.m_Globals.size());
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
        uint16_t gflags = 0;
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
        m_W.WriteU16(gflags);
        m_W.WriteVarUint(g.m_Size);
        m_W.WriteVarUint(g.m_Align);
        m_W.WriteRawString(g.m_Image);
    }

    // Statement records
    m_W.WriteVarUint(m.m_StatementRecords.size());
    for (const auto& sr : m.m_StatementRecords)
    {
        WriteType(sr.m_InterfaceType);
        WriteType(sr.m_Target);
        m_W.WriteSpan(sr.m_Span);
        m_W.WriteSpan(sr.m_InterfaceSpan);
        m_W.WriteSpan(sr.m_TargetSpan);
        m_W.WriteVarUint(sr.m_Types.size());
        for (const auto& at : sr.m_Types)
        {
            WriteAssocType(at);
        }
        WriteTargetPreds(sr.m_TargetConditions);
        WriteGenericParams(sr.m_StatementGenerics);
        WriteOptType(sr.m_ResolvedTarget);
        m_W.WriteBool(sr.m_Poisoned);
        m_W.WriteBool(sr.m_UnsafeMarker);
    }

    // Conformances
    m_W.WriteVarUint(m.m_Conformances.size());
    for (const auto& cd : m.m_Conformances)
    {
        WriteType(cd.m_InterfaceType);
        WriteType(cd.m_Target);
        m_W.WriteSpan(cd.m_Span);
        m_W.WriteSpan(cd.m_InterfaceSpan);
        m_W.WriteSpan(cd.m_TargetSpan);
        m_W.WriteBool(cd.m_UnsafeMarker);
        m_W.WriteBool(cd.m_Negated);
        m_W.WriteSpan(cd.m_StatementSpan);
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

    // Associated definitions
    m_W.WriteVarUint(m.m_AssociatedDefinitions.size());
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

    // ExplicitOwnerArgs
    m_W.WriteVarUint(m.m_ExplicitOwnerArgs.size());
    for (const auto& eo : m.m_ExplicitOwnerArgs)
    {
        m_W.WriteString(eo.m_Owner);
        m_W.WriteString(eo.m_Suggestion);
        m_W.WriteSpan(eo.m_Span);
        m_W.WriteVarUint(eo.m_Respell.size());
        for (const auto& rs : eo.m_Respell)
        {
            m_W.WriteString(rs);
        }
    }

    // Static assertions
    m_W.WriteVarUint(m.m_StaticAsserts.size());
    for (const auto& sa : m.m_StaticAsserts)
    {
        WriteOptExpr(sa.m_Expr.Get());
        m_W.WriteSpan(sa.m_Span);
        WriteTargetPreds(sa.m_TargetConditions);
    }
}

} // namespace Agni::SnapshotInternal
