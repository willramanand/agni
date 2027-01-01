#include "cache/snapshot/PackageSurfaceInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::SnapshotInternal
{

namespace
{

void WriteDefaultExprCanonical(BinWriter& w, AstWriter& aw, const Expr& e)
{
    w.WriteU8(static_cast<uint8_t>(e.m_Kind));
    w.WriteU8(static_cast<uint8_t>(e.m_Literal));
    w.WriteString(e.m_Text);
    w.WriteBool(e.m_TypeLevelPath);
    aw.WriteType(e.m_Type);
    w.WriteBool(static_cast<bool>(e.m_Constant));
    if (e.m_Constant)
    {
        w.WriteWide(*e.m_Constant);
    }
    w.WriteBool(e.m_FloatingConstant.has_value());
    if (e.m_FloatingConstant)
    {
        w.WriteF64(*e.m_FloatingConstant);
    }
    w.WriteString(e.m_LinkName);
    if (e.m_Kind == Expr::Kind::Variant)
    {
        w.WriteVarInt(e.m_Symbol);
    }
    w.WriteVarUint(e.m_Args.size());
    for (const auto& arg : e.m_Args)
    {
        w.WriteBool(arg != nullptr);
        if (arg)
        {
            WriteDefaultExprCanonical(w, aw, *arg);
        }
    }
    w.WriteBool(e.m_UpdateBase != nullptr);
    if (e.m_UpdateBase)
    {
        WriteDefaultExprCanonical(w, aw, *e.m_UpdateBase);
    }
}

} // namespace

void WriteFnDeclSignature(BinWriter& w, AstWriter& aw, const Function& f)
{
    w.WriteString(f.m_Name);
    w.WriteString(f.m_LinkName);
    aw.WriteBuiltinAnns(f.m_Annotations);
    aw.WriteUserAnns(f.m_UserAnnotations);
    w.WriteString(f.m_InlineHint);
    w.WriteString(f.m_DestructorTarget);
    w.WriteU8(static_cast<uint8_t>(f.m_Abi));
    w.WriteVarInt(f.m_DynSlot);
    uint64_t flags = 0;
    const auto k_SetBit = [&](unsigned bit, bool v)
    {
        if (v)
        {
            flags |= (uint64_t{1} << bit);
        }
    };
    k_SetBit(0, f.m_CVariadic);
    k_SetBit(1, f.m_PublicSymbol);
    k_SetBit(2, f.m_Receiver);
    k_SetBit(3, f.m_UnsafeFunction);
    k_SetBit(4, f.m_ConstFn);
    k_SetBit(5, f.m_ConstReady);
    k_SetBit(6, f.m_NeverResult);
    k_SetBit(7, f.m_AsyncFunction);
    k_SetBit(9, f.m_DefaultBodyTemplate);
    k_SetBit(10, f.m_HasDefaultBody);
    k_SetBit(11, f.m_AssociatedSyntax);
    flags |= (static_cast<uint64_t>(f.m_WrittenReceiverMode) & 0x7u) << 12u;
    w.WriteU8(static_cast<uint8_t>(f.m_CAbi));
    w.WriteVarUint(flags);
    aw.WriteGenericParams(f.m_Generics);
    aw.WriteGenericParams(f.m_OwnerBounds);
    w.WriteVarUint(f.m_OwnerGenerics);
    aw.WriteOptType(f.m_MethodType);
    w.WriteBool(f.m_ConformanceStatement.has_value());
    if (f.m_ConformanceStatement)
    {
        w.WriteVarUint(*f.m_ConformanceStatement);
    }
    aw.WriteOptType(f.m_ReceiverPath);
    aw.WriteOptType(f.m_ConformanceQualifier);
    aw.WriteIfaceRef(f.m_BoundInterface);
    aw.WriteIfaceRef(f.m_DynInterface);
    aw.WriteType(f.m_Result);
    w.WriteVarUint(f.m_Parameters.size());
    for (const auto& p : f.m_Parameters)
    {
        w.WriteString(p.m_Name);
        aw.WriteType(p.m_Type);
        w.WriteBool(p.m_MutableBinding);
        w.WriteBool(p.m_RawAddress);
        w.WriteBool(p.m_Params);
        uint8_t pflags = 0;
        if (p.m_Pinning)
        {
            pflags |= 1u;
        }
        if (p.m_HasDefault)
        {
            pflags |= 2u;
        }
        w.WriteU8(pflags);
        if (p.m_HasDefault)
        {
            w.WriteBool(p.m_DefaultExpr != nullptr);
            if (p.m_DefaultExpr)
            {
                WriteDefaultExprCanonical(w, aw, *p.m_DefaultExpr);
            }
        }
    }
    aw.WriteTargetPreds(f.m_TargetConditions);
}

void WriteFnBorrowSurface(BinWriter& w, AstWriter& aw, const Function& f)
{
    w.WriteString(f.m_Name);
    w.WriteString(f.m_BorrowFrom);
    w.WriteVarUint(f.m_BorrowFromFields.size());
    for (const auto& s : f.m_BorrowFromFields)
    {
        w.WriteString(s);
    }
    w.WriteVarUint(f.m_BorrowField.size());
    for (const size_t k_X : f.m_BorrowField)
    {
        w.WriteVarUint(k_X);
    }
    w.WriteBool(f.m_BorrowSource.has_value());
    if (f.m_BorrowSource)
    {
        w.WriteVarUint(*f.m_BorrowSource);
    }
    w.WriteVarUint(f.m_BorrowFromMore.size());
    for (const auto& s : f.m_BorrowFromMore)
    {
        w.WriteString(s);
    }
    w.WriteBool(f.m_BorrowSourcesMore != nullptr);
    if (f.m_BorrowSourcesMore)
    {
        w.WriteVarUint(f.m_BorrowSourcesMore->size());
        for (const size_t k_X : *f.m_BorrowSourcesMore)
        {
            w.WriteVarUint(k_X);
        }
    }
    w.WriteVarUint(f.m_ReceiverViewEntries.size());
    for (const auto& s : f.m_ReceiverViewEntries)
    {
        w.WriteString(s);
    }
    aw.WriteReceiverView(f.m_ExportedReceiverView);
    aw.WriteReceiverView(f.m_InferredReceiverView);
    aw.WriteStorePlan(f.m_StoreInto);
    uint16_t bflags = 0;
    if (f.m_BorrowCarried)
    {
        bflags |= (1u << 0u);
    }
    if (f.m_LinearConsumer)
    {
        bflags |= (1u << 1u);
    }
    if (f.m_FreshLoan)
    {
        bflags |= (1u << 2u);
    }
    if (f.m_CarriedView)
    {
        bflags |= (1u << 3u);
    }
    if (f.m_StoreResult)
    {
        bflags |= (1u << 4u);
    }
    if (f.m_ScopedSpawn)
    {
        bflags |= (1u << 5u);
    }
    if (f.m_ScopeEntry)
    {
        bflags |= (1u << 6u);
    }
    w.WriteU16(bflags);
    w.WriteVarUint(f.m_ReplacesParameters.size());
    for (const bool k_Bit : f.m_ReplacesParameters)
    {
        w.WriteBool(k_Bit);
    }
}

void WriteStructLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program, const Structure& s)
{
    w.WriteString(s.m_Name);
    w.WriteString(s.m_ModuleName);
    aw.WriteType(s.m_Type);
    aw.WriteGenericParams(s.m_Generics);
    w.WriteVarUint(s.m_Fields.size());
    for (const auto& fld : s.m_Fields)
    {
        aw.WriteType(fld.m_Type);
        aw.WriteBuiltinAnns(fld.m_Annotations);
    }
    uint32_t lflags = 0;
    const auto k_SetBit = [&](unsigned bit, bool v)
    {
        if (v)
        {
            lflags |= (uint32_t{1} << bit);
        }
    };
    k_SetBit(0, s.m_CLayout);
    k_SetBit(1, s.m_CUnion);
    k_SetBit(2, s.m_CEnum);
    k_SetBit(3, s.m_COpaque);
    k_SetBit(4, s.m_RefStruct);
    k_SetBit(5, s.m_Linear);
    k_SetBit(6, s.m_Distinct);
    k_SetBit(7, s.m_NotCopy);
    k_SetBit(8, s.m_PromisedCopy);
    k_SetBit(9, s.m_PromisedPlain);
    w.WriteVarUint(lflags);
    w.WriteVarUint(s.m_CEnumMembers.size());
    for (const auto& member : s.m_CEnumMembers)
    {
        w.WriteString(member.m_Name);
        w.WriteString(member.m_Value);
    }
    aw.WriteBuiltinAnns(s.m_Annotations);
    if (program.m_NominalLayouts)
    {
        if (const auto k_It = program.m_NominalLayouts->find(s.m_Type.m_Name.Str());
            k_It != program.m_NominalLayouts->end())
        {
            w.WriteBool(true);
            w.WriteVarUint(k_It->second.m_Size);
            w.WriteVarUint(k_It->second.m_Align);
        }
        else
        {
            w.WriteBool(false);
        }
    }
    if (program.m_NominalDepths)
    {
        if (const auto k_It = program.m_NominalDepths->find(s.m_Type.m_Name.Str());
            k_It != program.m_NominalDepths->end())
        {
            w.WriteBool(true);
            w.WriteVarUint(k_It->second);
        }
        else
        {
            w.WriteBool(false);
        }
    }
}

void WriteEnumLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program, const Enumeration& e)
{
    w.WriteString(e.m_Name);
    w.WriteString(e.m_ModuleName);
    aw.WriteType(e.m_Type);
    aw.WriteGenericParams(e.m_Generics);
    aw.WriteOptType(e.m_ReprType);
    w.WriteBool(e.m_RefEnum);
    w.WriteBool(e.m_Linear);
    w.WriteBool(e.m_NotCopy);
    w.WriteBool(e.m_PromisedCopy);
    w.WriteBool(e.m_PromisedPlain);
    w.WriteVarUint(e.m_Variants.size());
    for (const auto& v : e.m_Variants)
    {
        w.WriteString(v.m_Name);
        w.WriteBool(v.m_Inactive);
        w.WriteBool(v.m_Wraps);
        w.WriteBool(v.m_HasDiscriminant);
        w.WriteWide(v.m_DiscriminantValue);
        w.WriteVarUint(v.m_Fields.size());
        for (const auto& f : v.m_Fields)
        {
            aw.WriteType(f.m_Type);
        }
    }
    if (program.m_NominalLayouts)
    {
        if (const auto k_It = program.m_NominalLayouts->find(e.m_Type.m_Name.Str());
            k_It != program.m_NominalLayouts->end())
        {
            w.WriteBool(true);
            w.WriteVarUint(k_It->second.m_Size);
            w.WriteVarUint(k_It->second.m_Align);
        }
        else
        {
            w.WriteBool(false);
        }
    }
    if (program.m_NominalDepths)
    {
        if (const auto k_It = program.m_NominalDepths->find(e.m_Type.m_Name.Str());
            k_It != program.m_NominalDepths->end())
        {
            w.WriteBool(true);
            w.WriteVarUint(k_It->second);
        }
        else
        {
            w.WriteBool(false);
        }
    }
}

void PkgReachState::MarkStruct(const Structure* s, const Module* m)
{
    if (!s || !m_VisitedStructs.insert(s).second)
    {
        return;
    }
    const bool k_Exported = m ? IsPkgExportedName(*m, s->m_PublicSymbol, s->m_Name) : s->m_PublicSymbol;
    if (!k_Exported)
    {
        m_ExtraPrivateStructs.push_back(s);
    }
    for (const auto& f : s->m_Fields)
    {
        MarkType(f.m_Type);
    }
}

void PkgReachState::MarkEnum(const Enumeration* e, const Module* m)
{
    if (!e || !m_VisitedEnums.insert(e).second)
    {
        return;
    }
    const bool k_Exported = m ? IsPkgExportedName(*m, e->m_PublicSymbol, e->m_Name) : e->m_PublicSymbol;
    if (!k_Exported)
    {
        m_ExtraPrivateEnums.push_back(e);
    }
    if (e->m_ReprType)
    {
        MarkType(*e->m_ReprType);
    }
    for (const auto& v : e->m_Variants)
    {
        for (const auto& f : v.m_Fields)
        {
            MarkType(f.m_Type);
        }
    }
}

void PkgReachState::MarkConst(const Constant* c, const Module* m)
{
    if (!c || !m_VisitedConsts.insert(c).second)
    {
        return;
    }
    const bool k_Exported = m ? IsPkgExportedName(*m, c->m_PublicSymbol, c->m_Name) : c->m_PublicSymbol;
    if (!k_Exported && !c->m_Name.starts_with("$default$"))
    {
        m_ExtraPrivateConsts.push_back(c);
    }
    MarkType(c->m_Type);
    if (c->m_Expr)
    {
        MarkExpr(*c->m_Expr);
    }
}

void PkgReachState::MarkType(const Type& t)
{
    if (!t.m_Name.Empty())
    {
        if (const auto k_Sit = m_StructsByName.find(t.m_Name.Str()); k_Sit != m_StructsByName.end())
        {
            MarkStruct(k_Sit->second.first, k_Sit->second.second);
        }
        if (const auto k_Eit = m_EnumsByName.find(t.m_Name.Str()); k_Eit != m_EnumsByName.end())
        {
            MarkEnum(k_Eit->second.first, k_Eit->second.second);
        }
    }
    if (t.m_Element)
    {
        MarkType(*t.m_Element);
    }
    if (t.m_Error)
    {
        MarkType(*t.m_Error);
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            MarkType(a.m_Type);
            if (a.m_Value)
            {
                MarkExpr(*a.m_Value);
            }
        }
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            MarkType(p);
        }
    }
    if (t.m_LengthExpr)
    {
        MarkExpr(*t.m_LengthExpr);
    }
}

void PkgReachState::MarkFn(const Function* f, const Module* m)
{
    if (!f || !m_VisitedFns.insert(f).second)
    {
        return;
    }
    const bool k_Exported = m ? IsPkgExportedFn(*m, *f) : (f->m_PublicSymbol || f->m_ConformanceStatement.has_value());
    if (!k_Exported)
    {
        m_ExtraPrivateFns.push_back(f);
    }
    MarkType(f->m_Result);
    for (const auto& p : f->m_Parameters)
    {
        MarkType(p.m_Type);
        if (p.m_HasDefault && p.m_DefaultExpr)
        {
            MarkExpr(*p.m_DefaultExpr);
        }
    }
    if (f->m_Body)
    {
        MarkStmt(*f->m_Body);
    }
    if (f->m_AsyncFunction && f->m_AsyncPoll && f->m_AsyncPoll->m_Body)
    {
        MarkStmt(*f->m_AsyncPoll->m_Body);
    }
}

void PkgReachState::MarkExpr(const Expr& e)
{
    MarkType(e.m_Type);
    if (e.m_CastType.Present())
    {
        MarkType(e.m_CastType.Get());
    }
    if (e.m_TypeArgs)
    {
        for (const auto& a : *e.m_TypeArgs)
        {
            MarkType(a.m_Type);
            if (a.m_Value)
            {
                MarkExpr(*a.m_Value);
            }
        }
    }
    if (!e.m_LinkName.Empty())
    {
        if (const auto k_Fit = m_FnsByLink.find(e.m_LinkName); k_Fit != m_FnsByLink.end())
        {
            MarkFn(k_Fit->second.first, k_Fit->second.second);
        }
        if (const auto k_Cit = m_ConstsByLink.find(e.m_LinkName); k_Cit != m_ConstsByLink.end())
        {
            MarkConst(k_Cit->second.first, k_Cit->second.second);
        }
    }
    if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
    {
        const Function* gen = e.m_InstanceCall->m_Generic;
        if (!gen->m_LinkName.empty())
        {
            if (const auto k_Fit = m_FnsByLink.find(gen->m_LinkName); k_Fit != m_FnsByLink.end())
            {
                MarkFn(k_Fit->second.first, k_Fit->second.second);
            }
        }
        else if (const auto k_Oit = m_OwnedFnModules.find(gen); k_Oit != m_OwnedFnModules.end())
        {
            MarkFn(gen, k_Oit->second);
        }
    }
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            MarkExpr(*a);
        }
    }
    if (e.m_Count)
    {
        MarkExpr(*e.m_Count);
    }
    if (e.m_UpdateBase)
    {
        MarkExpr(*e.m_UpdateBase);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (const auto& t : arm->m_Types)
        {
            MarkType(t);
        }
        for (const auto& vp : arm->m_Values)
        {
            if (vp.m_Low)
            {
                MarkExpr(*vp.m_Low);
            }
            if (vp.m_High)
            {
                MarkExpr(*vp.m_High);
            }
        }
        if (arm->m_Guard)
        {
            MarkExpr(*arm->m_Guard);
        }
        if (arm->m_Expr)
        {
            MarkExpr(*arm->m_Expr);
        }
        if (arm->m_Body)
        {
            MarkStmt(*arm->m_Body);
        }
    }
}

void PkgReachState::MarkStmt(const Stmt& s)
{
    if (s.m_Annotation)
    {
        MarkType(*s.m_Annotation);
    }
    MarkType(s.m_Type);
    if (s.m_Expr)
    {
        MarkExpr(*s.m_Expr);
    }
    if (s.m_Condition)
    {
        MarkExpr(*s.m_Condition);
    }
    if (s.m_Place)
    {
        MarkExpr(*s.m_Place);
    }
    for (const auto& st : s.m_Statements)
    {
        if (st)
        {
            MarkStmt(*st);
        }
    }
    if (s.m_Body)
    {
        MarkStmt(*s.m_Body);
    }
    if (s.m_Otherwise)
    {
        MarkStmt(*s.m_Otherwise);
    }
    if (s.m_Init)
    {
        MarkStmt(*s.m_Init);
    }
    if (s.m_Increment)
    {
        MarkStmt(*s.m_Increment);
    }
}

} // namespace Agni::SnapshotInternal
