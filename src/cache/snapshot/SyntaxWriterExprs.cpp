#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "model/Ast.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteOptExpr(const Expr* e) {
  w.WriteBool(e != nullptr);
  if (e) {
    WriteExpr(*e);
  }
}

void AstEncoder::WriteOptStmt(const Stmt* s) {
  w.WriteBool(s != nullptr);
  if (s) {
    WriteStmt(*s);
  }
}

void AstEncoder::WriteMatchPattern(const MatchPattern& p) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.WriteU8(static_cast<uint8_t>(p.m_Kind));
  w.WriteSpan(p.m_Span);
  w.WriteString(p.m_Name);
  WriteOptType(p.m_StructType);
  w.VecSize(p.m_Entries.size());
  for (const auto& e : p.m_Entries) {
    w.WriteString(e.m_Key);
    w.WriteSpan(e.m_Span);
    w.WriteBool(e.m_Sub != nullptr);
    if (e.m_Sub) {
      WriteMatchPattern(*e.m_Sub);
    }
  }
  w.VecSize(p.m_Values.size());
  for (const auto& vp : p.m_Values) {
    WriteOptExpr(vp.m_Low.Get());
    WriteOptExpr(vp.m_High.Get());
    w.WriteSpan(vp.m_Span);
    w.WriteBool(vp.m_Exclusive);
  }
  w.WriteBool(p.m_BoolVal);
  w.WriteVarUint(p.m_Arity);
  w.WriteBool(p.m_Rest);
}

void AstEncoder::WriteMatchArm(const MatchArm& arm) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.RegisterArm(&arm);
  w.WriteSpan(arm.m_Span);
  w.WriteString(arm.m_Variant);
  w.VecSize(arm.m_Fields.size());
  for (const auto& s : arm.m_Fields) {
    w.WriteString(s);
  }
  w.VecSize(arm.m_Bindings.size());
  for (const auto& s : arm.m_Bindings) {
    w.WriteString(s);
  }
  w.VecSize(arm.m_FieldIndices.size());
  for (const size_t x : arm.m_FieldIndices) {
    w.WriteVarUint(x);
  }
  w.VecSize(arm.m_Symbols.size());
  for (const int x : arm.m_Symbols) {
    w.WriteVarInt(x);
  }
  w.VecSize(arm.m_Types.size());
  for (const auto& t : arm.m_Types) {
    WriteType(t);
  }
  w.WriteVarUint(arm.m_VariantIndex);
  uint8_t flags = 0;
  if (arm.m_Wildcard) {
    flags |= (1u << 0);
  }
  if (arm.m_Terminates) {
    flags |= (1u << 1);
  }
  if (arm.m_Positional) {
    flags |= (1u << 2);
  }
  if (arm.m_IsStructPattern) {
    flags |= (1u << 3);
  }
  w.WriteU8(flags);
  w.VecSize(arm.m_Values.size());
  for (const auto& vp : arm.m_Values) {
    WriteOptExpr(vp.m_Low.Get());
    WriteOptExpr(vp.m_High.Get());
    w.WriteSpan(vp.m_Span);
    w.WriteBool(vp.m_Exclusive);
  }
  w.WriteBool(arm.m_Pattern != nullptr);
  if (arm.m_Pattern) {
    WriteMatchPattern(*arm.m_Pattern);
  }
  w.VecSize(arm.m_PayloadPatterns.size());
  for (const auto& pp : arm.m_PayloadPatterns) {
    w.WriteBool(pp != nullptr);
    if (pp) {
      WriteMatchPattern(*pp);
    }
  }
  w.WriteVarUint(arm.m_OrGroup);
  w.VecSize(arm.m_Alternatives.size());
  for (const auto& alt : arm.m_Alternatives) {
    w.WriteSpan(alt.m_Span);
    w.WriteString(alt.m_Variant);
    w.VecSize(alt.m_Fields.size());
    for (const auto& f : alt.m_Fields) {
      w.WriteString(f);
    }
    w.VecSize(alt.m_Bindings.size());
    for (const auto& b : alt.m_Bindings) {
      w.WriteString(b);
    }
    w.VecSize(alt.m_PayloadPatterns.size());
    for (const auto& pp : alt.m_PayloadPatterns) {
      w.WriteBool(pp != nullptr);
      if (pp) {
        WriteMatchPattern(*pp);
      }
    }
    w.WriteBool(alt.m_Positional);
  }
  WriteOptExpr(arm.m_Guard.Get());
  WriteOptExpr(arm.m_Expr.Get());
  WriteOptStmt(arm.m_Body.Get());
  WriteTargetPreds(arm.m_TargetConditions);
}

void AstEncoder::WriteExpr(const Expr& e) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.RegisterExpr(&e);
  w.WriteU8(static_cast<uint8_t>(e.m_Kind));
  w.WriteU8(static_cast<uint8_t>(e.m_Literal));
  w.WriteSpan(e.m_Span);
  w.WriteString(e.m_Text);
  uint32_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, e.m_Parenthesized);
  set_bit(1, e.m_RawValueRead);
  set_bit(2, e.m_RangeIndex);
  set_bit(3, e.m_RestDefaults);
  set_bit(4, e.m_TypeArgsOnType);
  set_bit(5, e.m_SelfSpelled);
  set_bit(6, e.m_ParamsPack);
  set_bit(7, e.m_BorrowCarried);
  set_bit(8, e.m_IsPlace);
  set_bit(9, e.m_MutablePlace);
  set_bit(11, e.m_RedundantCast);
  set_bit(12, e.m_UnionMember);
  set_bit(13, e.m_Terminates);
  set_bit(14, e.m_StatementMatch);
  set_bit(15, e.m_OperandsFirst);
  set_bit(16, e.m_FreshLoan);
  set_bit(17, e.m_CarriedView);
  set_bit(18, e.m_StoreResult);
  set_bit(19, e.m_MovesOpaqueInputs);
  set_bit(20, e.m_ScopedSpawn);
  set_bit(21, e.m_Interpolation);
  set_bit(22, e.m_Prechecked);
  set_bit(23, e.m_ResultConstructor);
  set_bit(24, e.m_LayoutQuery);
  set_bit(25, e.m_EmbedPending);
  set_bit(26, e.m_Autoref);
  w.WriteU32(flags);

  uint16_t ext = 0;
  if (!e.m_Args.empty()) {
    ext |= (1u << 0);
  }
  if (!e.m_Arms.empty()) {
    ext |= (1u << 1);
  }
  if (e.m_Count) {
    ext |= (1u << 2);
  }
  if (e.m_CastType.Present()) {
    ext |= (1u << 3);
  }
  if (e.m_Constant) {
    ext |= (1u << 4);
  }
  if (e.m_FloatingConstant) {
    ext |= (1u << 5);
  }
  if (e.m_Symbol != -1 || e.m_DynSlot != -1 || e.m_Wrap != -1) {
    ext |= (1u << 6);
  }
  if (!e.m_LinkName.Empty()) {
    ext |= (1u << 7);
  }
  if (e.m_TypeArgs) {
    ext |= (1u << 8);
  }
  if (e.m_BoundArguments) {
    ext |= (1u << 9);
  }
  if (e.m_BorrowSource || !e.m_BorrowField.empty() || e.m_BorrowSourcesMore) {
    ext |= (1u << 10);
  }
  if (e.m_PackedAlign != 0 || e.m_BitWidth != 0 || e.m_TreeDepth != 1 ||
      e.m_ModuleSegments != 0) {
    ext |= (1u << 11);
  }
  if (!e.m_FieldNames.empty() || !e.m_FieldIndices.empty()) {
    ext |= (1u << 12);
  }
  w.WriteU16(ext);
  WriteType(e.m_Type);

  if (ext & (1u << 0)) {
    w.VecSize(e.m_Args.size());
    for (const auto& a : e.m_Args) {
      WriteOptExpr(a.Get());
    }
  }
  if (ext & (1u << 1)) {
    w.VecSize(e.m_Arms.size());
    for (const auto& arm : e.m_Arms) {
      w.WriteBool(arm != nullptr);
      if (arm) {
        WriteMatchArm(*arm);
      }
    }
  }
  if (ext & (1u << 2)) {
    WriteExpr(*e.m_Count);
  }
  if (ext & (1u << 3)) {
    WriteType(e.m_CastType.Get());
  }
  if (ext & (1u << 4)) {
    w.WriteWideConst(e.m_Constant);
  }
  if (ext & (1u << 5)) {
    w.WriteF64(*e.m_FloatingConstant);
  }
  if (ext & (1u << 6)) {
    w.WriteVarInt(e.m_Symbol);
    w.WriteVarInt(e.m_DynSlot);
    w.WriteVarInt(e.m_Wrap);
  }
  if (ext & (1u << 7)) {
    w.WriteString(e.m_LinkName);
  }
  if (ext & (1u << 8)) {
    WriteTypeArgs(*e.m_TypeArgs);
  }
  if (ext & (1u << 9)) {
    w.VecSize(e.m_BoundArguments->size());
    for (const auto& t : *e.m_BoundArguments) {
      WriteType(t);
    }
  }
  if (ext & (1u << 10)) {
    w.WriteBool(e.m_BorrowSource.has_value());
    if (e.m_BorrowSource) {
      w.WriteVarUint(*e.m_BorrowSource);
    }
    w.VecSize(e.m_BorrowField.size());
    for (const size_t idx : e.m_BorrowField) {
      w.WriteVarUint(idx);
    }
    w.WriteBool(e.m_BorrowSourcesMore != nullptr);
    if (e.m_BorrowSourcesMore) {
      w.VecSize(e.m_BorrowSourcesMore->size());
      for (const size_t idx : *e.m_BorrowSourcesMore) {
        w.WriteVarUint(idx);
      }
    }
  }
  if (ext & (1u << 11)) {
    w.WriteVarUint(e.m_PackedAlign);
    w.WriteVarUint(e.m_BitWidth);
    w.WriteVarUint(e.m_TreeDepth);
    w.WriteVarUint(e.m_ModuleSegments);
  }
  if (ext & (1u << 12)) {
    w.VecSize(e.m_FieldNames.size());
    for (const auto& fn : e.m_FieldNames) {
      w.WriteString(fn);
    }
    w.VecSize(e.m_FieldIndices.size());
    for (const size_t fi : e.m_FieldIndices) {
      w.WriteVarUint(fi);
    }
  }
}

void AstEncoder::WriteStmt(const Stmt& s) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.RegisterStmt(&s);
  w.WriteU8(static_cast<uint8_t>(s.m_Kind));
  uint16_t flags = 0;
  if (s.m_MutableBinding) {
    flags |= (1u << 0);
  }
  if (s.m_ValueFirst) {
    flags |= (1u << 1);
  }
  if (s.m_UnsafeBlock) {
    flags |= (1u << 2);
  }
  if (s.m_IfLetPattern) {
    flags |= (1u << 3);
  }
  if (s.m_RangeFor) {
    flags |= (1u << 4);
  }
  if (s.m_ForIn) {
    flags |= (1u << 5);
  }
  if (s.m_ForExclusive) {
    flags |= (1u << 6);
  }
  if (s.m_ForEnumerate) {
    flags |= (1u << 7);
  }
  if (s.m_DestructurePart) {
    flags |= (1u << 8);
  }
  if (s.m_DestructureEnd) {
    flags |= (1u << 9);
  }
  if (s.m_Destructure) {
    flags |= (1u << 10);
  }
  if (s.m_ConstFor) {
    flags |= (1u << 11);
  }
  if (s.m_Annotation) {
    flags |= (1u << 12);
  }
  if (!s.m_Op.Empty() || !s.m_Label.Empty()) {
    flags |= (1u << 13);
  }
  if (s.m_AsyncLet) {
    flags |= (1u << 14);
  }
  if (s.m_ConsumeSelf) {
    flags |= (1u << 15);
  }
  w.WriteU16(flags);
  w.WriteSpan(s.m_Span);
  w.WriteVarInt(s.m_Symbol);
  w.WriteVarInt(s.m_LoopDepth);
  w.WriteString(s.m_Name);
  if (flags & (1u << 13)) {
    w.WriteString(s.m_Op);
    w.WriteString(s.m_Label);
  }
  if (s.m_Destructure) {
    const auto& d = *s.m_Destructure;
    WriteType(d.m_Type);
    w.VecSize(d.m_Fields.size());
    for (const auto& x : d.m_Fields) {
      w.WriteString(x);
    }
    w.VecSize(d.m_Names.size());
    for (const auto& x : d.m_Names) {
      w.WriteString(x);
    }
    w.VecSize(d.m_Spans.size());
    for (const auto& x : d.m_Spans) {
      w.WriteSpan(x);
    }
    w.VecSize(d.m_Indices.size());
    for (const size_t x : d.m_Indices) {
      w.WriteVarUint(x);
    }
    w.WriteVarUint(d.m_Arity);
    w.WriteBool(d.m_Rest);
    w.WriteBool(d.m_Tuple);
    w.WriteBool(d.m_AllowRef);
  }
  if (s.m_ConstFor) {
    const auto& cf = *s.m_ConstFor;
    w.WriteU8(static_cast<uint8_t>(cf.m_Kind));
    w.WriteString(cf.m_VarName);
    w.WriteSpan(cf.m_VarSpan);
    w.WriteString(cf.m_ParamName);
    WriteGenericParams(cf.m_Bounds);
    w.VecSize(cf.m_PrefixTypes.size());
    for (const auto& pt : cf.m_PrefixTypes) {
      WriteType(pt);
    }
    WriteType(cf.m_TargetType);
    WriteType(cf.m_FieldType);
    w.WriteVarInt(cf.m_ParentVariantSymbol);
  }
  if (s.m_Annotation) {
    WriteType(*s.m_Annotation);
  }
  WriteType(s.m_Type);
  WriteOptExpr(s.m_Expr.Get());
  WriteOptExpr(s.m_Condition.Get());
  WriteOptExpr(s.m_Place.Get());
  w.VecSize(s.m_Statements.size());
  for (const auto& st : s.m_Statements) {
    WriteOptStmt(st.Get());
  }
  WriteOptStmt(s.m_Body.Get());
  WriteOptStmt(s.m_Otherwise.Get());
  WriteOptStmt(s.m_Init.Get());
  WriteOptStmt(s.m_Increment.Get());
}

}  // namespace Agni::syntax_codec_internal
