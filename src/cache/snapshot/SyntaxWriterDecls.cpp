#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <string>

#include "model/Declarations.hpp"
#include "model/Module.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteField(const Field& f) {
  w.WriteString(f.m_Name);
  WriteType(f.m_Type);
  w.WriteSpan(f.m_Span);
  w.WriteBool(f.m_PublicSymbol);
  w.WriteBool(f.m_PackageOnly);
  w.WriteSpan(f.m_Doc);
  WriteBuiltinAnns(f.m_Annotations);
  WriteUserAnns(f.m_UserAnnotations);
  w.WriteBool(f.m_HasDefault);
}

void AstEncoder::WriteAssocType(const AssociatedType& at) {
  w.WriteString(at.m_Name);
  WriteOptType(at.m_Type);
  w.WriteSpan(at.m_Span);
  WriteOptType(at.m_Resolved);
  w.WriteBool(at.m_Ref);
  w.WriteSpan(at.m_Doc);
  w.WriteBool(at.m_Head != std::string::npos);
  if (at.m_Head != std::string::npos) {
    w.WriteVarUint(at.m_Head);
  }
  WriteGenericParams(at.m_Bound);
  w.WriteBool(at.m_BoundResolved);
}

void AstEncoder::WriteModule(const Module& m) {
  w.WriteString(m.m_Name);
  w.WriteSpan(m.m_DeclaredStdRoot);
  w.WriteSpan(m.m_Doc);
  w.WriteBool(m.m_Inactive);

  w.VecSize(m.m_Functions.size());
  for (const auto& f : m.m_Functions) {
    WriteFunction(f);
  }
  w.VecSize(m.m_Constants.size());
  for (const auto& c : m.m_Constants) {
    w.WriteString(c.m_Name);
    w.WriteString(c.m_LinkName);
    WriteType(c.m_Type);
    WriteOptExpr(c.m_Expr.Get());
    w.WriteSpan(c.m_Span);
    w.WriteBool(c.m_PublicSymbol);
    w.WriteVarInt(c.m_Symbol);
    WriteTargetPreds(c.m_TargetConditions);
    w.WriteBool(c.m_Poisoned);
    w.WriteBool(c.m_Placeholder);
    w.WriteBool(c.m_Late);
    w.WriteSpan(c.m_Doc);
  }
  w.VecSize(m.m_Aliases.size());
  for (const auto& a : m.m_Aliases) {
    w.WriteString(a.m_Name);
    WriteType(a.m_Target);
    w.WriteSpan(a.m_Span);
    w.WriteBool(a.m_PublicSymbol);
    WriteTargetPreds(a.m_TargetConditions);
    WriteGenericParams(a.m_Generics);
    WriteOptType(a.m_Resolved);
    w.WriteBool(a.m_Active);
    w.WriteVarUint(a.m_Level);
    w.WriteVarUint(a.m_Depth);
    w.WriteVarUint(a.m_ResultPositions);
    w.WriteBool(a.m_Poisoned);
    w.WriteBool(a.m_Placeholder);
    w.WriteSpan(a.m_Doc);
  }
  w.VecSize(m.m_Imports.size());
  for (const auto& im : m.m_Imports) {
    w.WriteString(im.m_Path);
    w.WriteString(im.m_Alias);
    w.WriteSpan(im.m_Span);
    WriteTargetPreds(im.m_TargetConditions);
    w.WriteBool(im.m_PublicSymbol);
    w.WriteString(im.m_CHeader);
  }
  w.VecSize(m.m_Structures.size());
  for (const auto& st : m.m_Structures) {
    w.WriteSpan(st.m_Span);
    w.WriteSpan(st.m_Doc);
    w.VecSize(st.m_Fields.size());
    for (const auto& fld : st.m_Fields) {
      WriteField(fld);
    }
    WriteGenericParams(st.m_Generics);
    w.VecSize(st.m_WrittenFields.size());
    for (const auto& wf : st.m_WrittenFields) {
      WriteType(wf);
    }
    w.VecSize(st.m_InstanceArgs.size());
    for (const auto& ia : st.m_InstanceArgs) {
      WriteType(ia);
    }
    WriteTargetPreds(st.m_TargetConditions);
    WriteBuiltinAnns(st.m_Annotations);
    WriteUserAnns(st.m_UserAnnotations);
    w.WriteU8(st.m_MetaAnnotationTargets);
    w.VecSize(st.m_CEnumMembers.size());
    for (const auto& cm : st.m_CEnumMembers) {
      w.WriteString(cm.m_Name);
      w.WriteString(cm.m_Value);
      w.WriteSpan(cm.m_Span);
    }
    w.VecSize(st.m_LinearConsumers.size());
    for (const auto& lc : st.m_LinearConsumers) {
      w.WriteString(lc);
    }
    w.WriteString(st.m_Name);
    w.WriteString(st.m_ModuleName);
    WriteType(st.m_Type);
    uint32_t sflags = 0;
    auto sbit = [&](unsigned bit, bool v) {
      if (v) {
        sflags |= (uint32_t{1} << bit);
      }
    };
    sbit(0, st.m_PublicSymbol);
    sbit(1, st.m_RootMade);
    sbit(2, st.m_NonRootUsed);
    sbit(3, st.m_Poisoned);
    sbit(4, st.m_Placeholder);
    sbit(5, st.m_CLayout);
    sbit(6, st.m_Reflect);
    sbit(7, st.m_CUnion);
    sbit(8, st.m_RefStruct);
    sbit(9, st.m_Tuple);
    sbit(10, st.m_Linear);
    sbit(11, st.m_ClosureMutable);
    sbit(12, st.m_ClosureOnce);
    sbit(13, st.m_Distinct);
    sbit(14, st.m_CEnum);
    sbit(15, st.m_COpaque);
    sbit(16, st.m_UnsafeShare);
    sbit(17, st.m_UnsafeTransfer);
    sbit(18, st.m_UnsafeReloadSafe);
    w.WriteU32(sflags);
    w.VecSize(st.m_ShareNeeds.size());
    for (const uint8_t x : st.m_ShareNeeds) {
      w.WriteU8(x);
    }
    w.VecSize(st.m_TransferNeeds.size());
    for (const uint8_t x : st.m_TransferNeeds) {
      w.WriteU8(x);
    }
    w.VecSize(st.m_ReloadSafeNeeds.size());
    for (const uint8_t x : st.m_ReloadSafeNeeds) {
      w.WriteU8(x);
    }
  }
  w.VecSize(m.m_Enumerations.size());
  for (const auto& en : m.m_Enumerations) {
    w.WriteString(en.m_Name);
    w.WriteString(en.m_ModuleName);
    WriteType(en.m_Type);
    w.WriteSpan(en.m_Span);
    w.WriteBool(en.m_PublicSymbol);
    WriteOptType(en.m_ReprType);
    w.WriteSpan(en.m_ReprSpan);
    w.VecSize(en.m_Variants.size());
    for (const auto& v : en.m_Variants) {
      w.WriteString(v.m_Name);
      w.WriteSpan(v.m_Span);
      w.VecSize(v.m_Fields.size());
      for (const auto& fld : v.m_Fields) {
        WriteField(fld);
      }
      w.WriteSpan(v.m_Doc);
      w.WriteBool(v.m_Wraps);
      WriteTargetPreds(v.m_TargetConditions);
      w.WriteBool(v.m_Inactive);
      WriteUserAnns(v.m_UserAnnotations);
      WriteOptExpr(v.m_Discriminant.get());
      w.WriteBool(v.m_HasDiscriminant);
      w.WriteWide(v.m_DiscriminantValue);
    }
    WriteBuiltinAnns(en.m_Annotations);
    WriteUserAnns(en.m_UserAnnotations);
    WriteGenericParams(en.m_Generics);
    w.VecSize(en.m_WrittenFields.size());
    for (const auto& wf : en.m_WrittenFields) {
      w.VecSize(wf.size());
      for (const auto& t : wf) {
        WriteType(t);
      }
    }
    WriteTargetPreds(en.m_TargetConditions);
    uint16_t eflags = 0;
    if (en.m_RefEnum) {
      eflags |= (1u << 0);
    }
    if (en.m_Linear) {
      eflags |= (1u << 1);
    }
    if (en.m_Poisoned) {
      eflags |= (1u << 2);
    }
    if (en.m_Placeholder) {
      eflags |= (1u << 3);
    }
    if (en.m_UnsafeShare) {
      eflags |= (1u << 4);
    }
    if (en.m_UnsafeTransfer) {
      eflags |= (1u << 5);
    }
    if (en.m_UnsafeReloadSafe) {
      eflags |= (1u << 6);
    }
    w.WriteU16(eflags);
    w.WriteSpan(en.m_Doc);
    w.VecSize(en.m_ShareNeeds.size());
    for (const uint8_t x : en.m_ShareNeeds) {
      w.WriteU8(x);
    }
    w.VecSize(en.m_TransferNeeds.size());
    for (const uint8_t x : en.m_TransferNeeds) {
      w.WriteU8(x);
    }
    w.VecSize(en.m_ReloadSafeNeeds.size());
    for (const uint8_t x : en.m_ReloadSafeNeeds) {
      w.WriteU8(x);
    }
  }
  w.VecSize(m.m_Globals.size());
  for (const auto& g : m.m_Globals) {
    w.WriteString(g.m_Name);
    w.WriteSpan(g.m_Span);
    WriteOptType(g.m_Annotation);
    WriteOptExpr(g.m_Initializer.Get());
    WriteType(g.m_Type);
    w.WriteString(g.m_LinkName);
    WriteTargetPreds(g.m_TargetConditions);
    WriteBuiltinAnns(g.m_Annotations);
    WriteUserAnns(g.m_UserAnnotations);
    w.WriteU8(g.m_MetaAnnotationTargets);
    w.WriteSpan(g.m_Doc);
    uint8_t gflags = 0;
    if (g.m_MutableBinding) {
      gflags |= (1u << 0);
    }
    if (g.m_PublicSymbol) {
      gflags |= (1u << 1);
    }
    if (g.m_CExtern) {
      gflags |= (1u << 2);
    }
    if (g.m_Dllimport) {
      gflags |= (1u << 3);
    }
    if (g.m_Poisoned) {
      gflags |= (1u << 4);
    }
    if (g.m_IsStatic) {
      gflags |= (1u << 5);
    }
    if (g.m_Writable) {
      gflags |= (1u << 6);
    }
    if (g.m_PerThread) {
      gflags |= (1u << 7);
    }
    w.WriteU8(gflags);
  }
  w.VecSize(m.m_Interfaces.size());
  for (const auto& iface : m.m_Interfaces) {
    w.WriteString(iface.m_Name);
    w.WriteString(iface.m_ModuleName);
    w.WriteSpan(iface.m_Span);
    w.WriteBool(iface.m_PublicSymbol);
    WriteGenericParams(iface.m_Generics);
    w.VecSize(iface.m_Requirements.size());
    for (const auto& req : iface.m_Requirements) {
      WriteFunction(req);
    }
    w.VecSize(iface.m_Types.size());
    for (const auto& at : iface.m_Types) {
      WriteAssocType(at);
    }
    w.VecSize(iface.m_Constants.size());
    for (const auto& ac : iface.m_Constants) {
      w.WriteString(ac.m_Name);
      WriteType(ac.m_Type);
      w.WriteSpan(ac.m_Span);
      w.WriteSpan(ac.m_Doc);
      w.WriteBool(ac.m_Head != std::string::npos);
      if (ac.m_Head != std::string::npos) {
        w.WriteVarUint(ac.m_Head);
      }
      WriteOptType(ac.m_Resolved);
    }
    WriteTargetPreds(iface.m_TargetConditions);
    w.WriteBool(iface.m_Poisoned);
    w.WriteBool(iface.m_Placeholder);
    w.WriteBool(iface.m_UnsafeInterface);
    w.WriteSpan(iface.m_Doc);
    WriteBuiltinAnns(iface.m_Annotations);
  }
  w.VecSize(m.m_StdOnly.size());
  for (const auto& pr : m.m_StdOnly) {
    w.WriteString(pr.first);
    w.WriteSpan(pr.second);
  }
  w.VecSize(m.m_PkgOnly.size());
  for (const auto& pr : m.m_PkgOnly) {
    w.WriteString(pr.first);
    w.WriteSpan(pr.second);
  }
  w.VecSize(m.m_Conformances.size());
  for (const auto& cd : m.m_Conformances) {
    WriteType(cd.m_InterfaceType);
    WriteType(cd.m_Target);
    w.WriteSpan(cd.m_Span);
    w.WriteSpan(cd.m_InterfaceSpan);
    w.WriteSpan(cd.m_TargetSpan);
    w.WriteSpan(cd.m_StatementSpan);
    w.WriteBool(cd.m_UnsafeMarker);
    w.WriteBool(cd.m_Negated);
    w.WriteBool(cd.m_Statement);
    WriteTargetPreds(cd.m_TargetConditions);
    WriteGenericParams(cd.m_StatementGenerics);
    w.WriteSpan(cd.m_Doc);
    WriteOptType(cd.m_ResolvedTarget);
    w.WriteBool(cd.m_StatementRecord.has_value());
    if (cd.m_StatementRecord) {
      w.WriteVarUint(*cd.m_StatementRecord);
    }
    w.WriteBool(cd.m_Owner.has_value());
    if (cd.m_Owner) {
      w.WriteVarUint(*cd.m_Owner);
    }
    w.WriteBool(cd.m_OwnerEnumeration);
    w.WriteBool(cd.m_Poisoned);
  }
  w.VecSize(m.m_AssociatedDefinitions.size());
  for (const auto& ad : m.m_AssociatedDefinitions) {
    WriteType(ad.m_Owner);
    WriteOptType(ad.m_Interface);
    w.WriteString(ad.m_Name);
    WriteType(ad.m_Type);
    w.WriteSpan(ad.m_Span);
    WriteTargetPreds(ad.m_TargetConditions);
    WriteOptType(ad.m_Resolved);
    w.WriteBool(ad.m_Statement);
    w.WriteBool(ad.m_Poisoned);
  }
  w.VecSize(m.m_ExplicitOwnerArgs.size());
  for (const auto& eo : m.m_ExplicitOwnerArgs) {
    w.WriteString(eo.m_Owner);
    w.WriteString(eo.m_Suggestion);
    w.WriteSpan(eo.m_Span);
    w.VecSize(eo.m_Respell.size());
    for (const auto& r : eo.m_Respell) {
      w.WriteString(r);
    }
  }
  w.VecSize(m.m_StaticAsserts.size());
  for (const auto& sa : m.m_StaticAsserts) {
    WriteOptExpr(sa.m_Expr.Get());
    w.WriteSpan(sa.m_Span);
    WriteTargetPreds(sa.m_TargetConditions);
  }
  w.VecSize(m.m_ConditionInputs.size());
  for (const auto& ci : m.m_ConditionInputs) {
    w.WriteString(ci);
  }
  WriteTargetPreds(m.m_TargetConditions);

  // Node pointer fixups (`embeds` and `condition_blocks`).
  w.VecSize(m.m_Embeds.size());
  for (const auto& em : m.m_Embeds) {
    w.WriteVarUint(em.m_Start);
    w.WriteBool(em.m_Node != nullptr);
    if (em.m_Node) {
      const auto it = w.expr_ids_.find(em.m_Node);
      if (it == w.expr_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
  }
  w.VecSize(m.m_ConditionBlocks.size());
  for (const auto& cb : m.m_ConditionBlocks) {
    WriteTargetPreds(cb.m_Conditions);
    w.WriteVarUint(cb.m_Start);
    w.WriteBool(cb.m_Block != nullptr);
    if (cb.m_Block) {
      const auto it = w.stmt_ids_.find(cb.m_Block);
      if (it == w.stmt_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
    w.WriteBool(cb.m_Match != nullptr);
    if (cb.m_Match) {
      const auto it = w.expr_ids_.find(cb.m_Match);
      if (it == w.expr_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
    w.WriteBool(cb.m_Arm != nullptr);
    if (cb.m_Arm) {
      const auto it = w.arm_ids_.find(cb.m_Arm);
      if (it == w.arm_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
  }
}

}  // namespace Agni::syntax_codec_internal
