#include "cache/snapshot/ModelWriter.hpp"

#include <cstdint>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteTargetPred(const TargetPredicate& p) {
  w.WriteU8(static_cast<uint8_t>(p.m_Kind));
  w.WriteString(p.m_Predicate);
  w.WriteString(p.m_Value);
  w.WriteSpan(p.m_Span);
  w.WriteVarUint(p.m_Children.size());
  for (const auto& c : p.m_Children) {
    WriteTargetPred(c);
  }
}

void AstWriter::WriteTargetPreds(const std::vector<TargetPredicate>& v) {
  w.WriteVarUint(v.size());
  for (const auto& p : v) {
    WriteTargetPred(p);
  }
}

void AstWriter::WriteBuiltinAnn(const BuiltinAnnotation& a) {
  w.WriteString(a.m_Space);
  w.WriteString(a.m_Name);
  w.WriteBool(a.m_Number.has_value());
  if (a.m_Number) {
    w.WriteVarUint(*a.m_Number);
  }
  w.WriteBool(a.m_Text.has_value());
  if (a.m_Text) {
    w.WriteString(*a.m_Text);
  }
  w.WriteSpan(a.m_Span);
  w.WriteVarUint(a.m_MoreTexts.size());
  for (const auto& mt : a.m_MoreTexts) {
    w.WriteString(mt);
  }
  w.WriteBool(a.m_Constant.has_value());
  if (a.m_Constant) {
    w.WriteString(*a.m_Constant);
  }
  w.WriteSpan(a.m_ConstantSpan);
}

void AstWriter::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v) {
  w.WriteVarUint(v.size());
  for (const auto& a : v) {
    WriteBuiltinAnn(a);
  }
}

void AstWriter::WriteUserAnn(const UserAnnotation& u) {
  w.WriteString(u.m_Path);
  w.WriteVarUint(u.m_SegmentSpans.size());
  for (const auto& s : u.m_SegmentSpans) {
    w.WriteSpan(s);
  }
  w.WriteSpan(u.m_PathSpan);
  w.WriteSpan(u.m_Span);
  WriteOptExpr(u.m_Init.get());
  w.WriteString(u.m_ResolvedStruct);
  w.WriteString(u.m_CanonicalValue);
  w.WriteString(u.m_DisplayValue);
  WriteOptExpr(u.m_Evaluated.get());
}

void AstWriter::WriteUserAnns(const std::vector<UserAnnotation>& v) {
  w.WriteVarUint(v.size());
  for (const auto& u : v) {
    WriteUserAnn(u);
  }
}

void AstWriter::WriteTypeArg(const TypeArgument& a) {
  WriteType(a.m_Type);
  WriteOptExpr(a.m_Value.get());
  w.WriteSpan(a.m_Span);
  w.WriteBool(a.m_Resolved);
}

void AstWriter::WriteTypeArgs(const TypeArguments& args) {
  w.WriteVarUint(args.size());
  for (const auto& a : args) {
    WriteTypeArg(a);
  }
}

void AstWriter::WriteType(const Type& t) {
  uint16_t flags = static_cast<uint16_t>(t.m_Form) & 0x0Fu;
  if (t.m_SelfSpelled) {
    flags |= (1u << 4);
  }
  if (t.m_Length != 0) {
    flags |= (1u << 5);
  }
  if (!t.m_LengthText.Empty()) {
    flags |= (1u << 6);
  }
  if (!t.m_Spelling.Empty()) {
    flags |= (1u << 7);
  }
  if (t.m_LengthExpr) {
    flags |= (1u << 8);
  }
  if (t.m_Element) {
    flags |= (1u << 9);
  }
  if (t.m_Error) {
    flags |= (1u << 10);
  }
  if (t.m_Traits) {
    flags |= (1u << 11);
  }
  if (t.m_Args) {
    flags |= (1u << 12);
  }
  if (t.m_Params) {
    flags |= (1u << 13);
  }
  if (!t.m_ParameterScope.Empty()) {
    flags |= (1u << 14);
  }
  w.WriteU16(flags);
  w.WriteString(t.m_Name.Str());
  if (!t.m_ParameterScope.Empty()) {
    w.WriteString(t.m_ParameterScope);
  }
  if (t.m_Length != 0) {
    w.WriteVarUint(t.m_Length);
  }
  if (!t.m_LengthText.Empty()) {
    w.WriteString(t.m_LengthText);
  }
  if (!t.m_Spelling.Empty()) {
    w.WriteString(t.m_Spelling);
  }
  if (t.m_LengthExpr) {
    WriteExpr(*t.m_LengthExpr);
  }
  if (t.m_Element) {
    WriteType(*t.m_Element);
  }
  if (t.m_Error) {
    WriteType(*t.m_Error);
  }
  if (t.m_Traits) {
    w.WriteVarUint(PackTraits(*t.m_Traits));
  }
  if (t.m_Args) {
    WriteTypeArgs(*t.m_Args);
  }
  if (t.m_Params) {
    w.WriteVarUint(t.m_Params->size());
    for (const auto& p : *t.m_Params) {
      WriteType(p);
    }
  }
}

void AstWriter::WriteOptType(const OptionalType& ot) {
  w.WriteBool(ot.HasValue());
  if (ot) {
    WriteType(*ot);
  }
}

void AstWriter::WriteGenericParam(const GenericParam& g) {
  w.WriteString(g.m_Name);
  w.WriteSpan(g.m_Span);
  w.WriteVarUint(g.m_Bounds.size());
  for (const auto& b : g.m_Bounds) {
    w.WriteString(b);
  }
  WriteOptType(g.m_ConstType);
  WriteOptType(g.m_DefaultType);
  WriteType(g.m_Type);
  w.WriteVarUint(g.m_Interfaces.size());
  for (const auto& [u, iface] : g.m_Interfaces) {
    (void)u;
    WriteIfaceRef(iface);
  }
  uint16_t flags = 0;
  if (g.m_Linear) {
    flags |= (1u << 0);
  }
  if (g.m_Ref) {
    flags |= (1u << 1);
  }
  if (g.m_CopyBound) {
    flags |= (1u << 2);
  }
  if (g.m_LinearBound) {
    flags |= (1u << 3);
  }
  if (g.m_PlainBound) {
    flags |= (1u << 4);
  }
  if (g.m_ShareBound) {
    flags |= (1u << 5);
  }
  if (g.m_TransferBound) {
    flags |= (1u << 6);
  }
  if (g.m_ReloadSafeBound) {
    flags |= (1u << 7);
  }
  if (g.m_RecordBound) {
    flags |= (1u << 8);
  }
  if (g.m_EnumBound) {
    flags |= (1u << 9);
  }
  if (g.m_FnBoundMutable) {
    flags |= (1u << 10);
  }
  if (g.m_FnBoundOnce) {
    flags |= (1u << 11);
  }
  if (g.m_RequiresResultFree) {
    flags |= (1u << 12);
  }
  if (g.m_RequiresSharedBorrows) {
    flags |= (1u << 13);
  }
  if (g.m_RequiresValue) {
    flags |= (1u << 14);
  }
  if (g.m_FnBoundLending) {
    flags |= (1u << 15);
  }
  w.WriteU16(flags);
  if (g.m_RequiresValue) {
    WriteUnitRef(g.m_RequiresValue->m_Unit);
    w.WriteSpan(g.m_RequiresValue->m_Span);
    w.WriteU8(std::to_underlying(g.m_RequiresValue->m_Kind));
  }
  w.WriteVarUint(g.m_BoundArgs.size());
  for (const auto& ba : g.m_BoundArgs) {
    w.WriteBool(ba != nullptr);
    if (ba) {
      WriteTypeArgs(*ba);
    }
  }
  w.WriteVarUint(g.m_InterfaceArgs.size());
  for (const auto& ia : g.m_InterfaceArgs) {
    w.WriteVarUint(ia.size());
    for (const auto& t : ia) {
      WriteType(t);
    }
  }
  WriteOptType(g.m_FnBound);
  WriteOptType(g.m_FnSignature);
  w.WriteVarUint(g.m_ResultMembers.size());
  for (const auto& member : g.m_ResultMembers) {
    w.WriteString(member.m_Name);
    // A new ref tag keeps v10's ordinary edges unchanged. Older
    // readers reject unknown tags before decoding a target.
    if (member.m_Wrapper) {
      w.WriteU8(4);
    }
    WriteFnRef(member.m_Target);
    if (member.m_Target) {
      w.WriteVarUint(member.m_Parameter);
      if (member.m_Wrapper) {
        WriteType(*member.m_Wrapper);
      }
    }
  }
  w.WriteVarUint(g.m_Projections.size());
  for (const auto& proj : g.m_Projections) {
    WriteGenericParam(proj);
  }
}

void AstWriter::WriteGenericParams(const std::vector<GenericParam>& v) {
  w.WriteVarUint(v.size());
  for (const auto& g : v) {
    WriteGenericParam(g);
  }
}

void AstWriter::WriteStorePlan(const StorePlan& sp) {
  w.WriteBool(sp != nullptr);
  if (!sp) {
    return;
  }
  w.WriteVarUint(sp->size());
  for (const auto& si : *sp) {
    w.WriteVarUint(si.m_Dest);
    uint8_t flags = 0;
    if (si.m_Exact) {
      flags |= 1u;
    }
    if (si.m_Whole) {
      flags |= 2u;
    }
    if (si.m_Opaque) {
      flags |= 4u;
    }
    w.WriteU8(flags);
    w.WriteVarUint(si.m_Sources.size());
    for (const auto& src : si.m_Sources) {
      w.WriteVarUint(src.m_Index);
      w.WriteU8(static_cast<uint8_t>(src.m_Kind));
    }
  }
}

void AstWriter::WriteInstanceCall(const InstanceCall& ic) {
  WriteFnRef(ic.m_Generic);
  w.WriteVarUint(ic.m_Args.size());
  for (const auto& a : ic.m_Args) {
    WriteType(a);
  }
}

}  // namespace Agni::snapshot_internal
