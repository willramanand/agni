#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <vector>

#include "cache/snapshot/SyntaxTraits.hpp"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteTargetPred(const TargetPredicate& p) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.WriteU8(static_cast<uint8_t>(p.m_Kind));
  w.WriteString(p.m_Predicate);
  w.WriteString(p.m_Value);
  w.WriteSpan(p.m_Span);
  w.VecSize(p.m_Children.size());
  for (const auto& c : p.m_Children) {
    WriteTargetPred(c);
  }
}

void AstEncoder::WriteTargetPreds(const std::vector<TargetPredicate>& v) {
  w.VecSize(v.size());
  for (const auto& p : v) {
    WriteTargetPred(p);
  }
}

void AstEncoder::WriteBuiltinAnn(const BuiltinAnnotation& a) {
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
  w.VecSize(a.m_MoreTexts.size());
  for (const auto& mt : a.m_MoreTexts) {
    w.WriteString(mt);
  }
  w.WriteBool(a.m_Constant.has_value());
  if (a.m_Constant) {
    w.WriteString(*a.m_Constant);
  }
  w.WriteSpan(a.m_ConstantSpan);
}

void AstEncoder::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v) {
  w.VecSize(v.size());
  for (const auto& a : v) {
    WriteBuiltinAnn(a);
  }
}

void AstEncoder::WriteUserAnn(const UserAnnotation& u) {
  w.WriteString(u.m_Path);
  w.VecSize(u.m_SegmentSpans.size());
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

void AstEncoder::WriteUserAnns(const std::vector<UserAnnotation>& v) {
  w.VecSize(v.size());
  for (const auto& u : v) {
    WriteUserAnn(u);
  }
}

void AstEncoder::WriteTypeArg(const TypeArgument& a) {
  WriteType(a.m_Type);
  WriteOptExpr(a.m_Value.get());
  w.WriteSpan(a.m_Span);
  w.WriteBool(a.m_Resolved);
}

void AstEncoder::WriteTypeArgs(const TypeArguments& args) {
  w.VecSize(args.size());
  for (const auto& a : args) {
    WriteTypeArg(a);
  }
}

void AstEncoder::WriteType(const Type& t) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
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
    w.VecSize(t.m_Params->size());
    for (const auto& p : *t.m_Params) {
      WriteType(p);
    }
  }
}

void AstEncoder::WriteOptType(const OptionalType& ot) {
  w.WriteBool(ot.HasValue());
  if (ot) {
    WriteType(*ot);
  }
}

void AstEncoder::WriteGenericParam(const GenericParam& g) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.WriteString(g.m_Name);
  w.WriteSpan(g.m_Span);
  w.VecSize(g.m_Bounds.size());
  for (const auto& b : g.m_Bounds) {
    w.WriteString(b);
  }
  WriteOptType(g.m_ConstType);
  uint32_t flags = 0;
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
  if (g.m_NoDropBound) {
    flags |= (1u << 14);
  }
  if (g.m_OwnedBound) {
    flags |= (1u << 15);
  }
  if (g.m_FnBoundLending) {
    flags |= (1u << 16);
  }
  w.WriteU32(flags);
  WriteOptType(g.m_DefaultType);
  WriteType(g.m_Type);
  w.VecSize(g.m_BoundArgs.size());
  for (const auto& ba : g.m_BoundArgs) {
    w.WriteBool(ba != nullptr);
    if (ba) {
      WriteTypeArgs(*ba);
    }
  }
  w.VecSize(g.m_InterfaceArgs.size());
  for (const auto& ia : g.m_InterfaceArgs) {
    w.VecSize(ia.size());
    for (const auto& t : ia) {
      WriteType(t);
    }
  }
  WriteOptType(g.m_FnBound);
  WriteOptType(g.m_FnSignature);
  w.VecSize(g.m_Projections.size());
  for (const auto& proj : g.m_Projections) {
    WriteGenericParam(proj);
  }
}

void AstEncoder::WriteGenericParams(const std::vector<GenericParam>& gs) {
  w.VecSize(gs.size());
  for (const auto& g : gs) {
    WriteGenericParam(g);
  }
}

}  // namespace Agni::syntax_codec_internal
