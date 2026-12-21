#include "cache/snapshot/ModelWriter.hpp"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/Binary.hpp"
#include "model/Ast.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteOptExpr(const Expr* e) {
  w.WriteBool(e != nullptr);
  if (e) {
    WriteExpr(*e);
  }
}

void AstWriter::WriteMatchValuePattern(const MatchValuePattern& vp) {
  WriteOptExpr(vp.m_Low.Get());
  WriteOptExpr(vp.m_High.Get());
  w.WriteSpan(vp.m_Span);
  w.WriteBool(vp.m_Exclusive);
}

void AstWriter::WriteMatchPattern(const MatchPattern& mp) {
  w.WriteU8(static_cast<uint8_t>(mp.m_Kind));
  w.WriteSpan(mp.m_Span);
  w.WriteString(mp.m_Name);
  WriteOptType(mp.m_StructType);
  w.WriteVarUint(mp.m_Entries.size());
  for (const auto& e : mp.m_Entries) {
    w.WriteString(e.m_Key);
    w.WriteSpan(e.m_Span);
    w.WriteBool(e.m_Sub != nullptr);
    if (e.m_Sub) {
      WriteMatchPattern(*e.m_Sub);
    }
  }
  w.WriteVarUint(mp.m_Values.size());
  for (const auto& v : mp.m_Values) {
    WriteMatchValuePattern(v);
  }
  w.WriteBool(mp.m_BoolVal);
  w.WriteVarUint(mp.m_Arity);
  w.WriteBool(mp.m_Rest);
}

void AstWriter::WriteMatchArm(const MatchArm& arm) {
  w.WriteSpan(arm.m_Span);
  w.WriteString(arm.m_Variant);
  w.WriteVarUint(arm.m_Fields.size());
  for (const auto& s : arm.m_Fields) {
    w.WriteString(s);
  }
  w.WriteVarUint(arm.m_Bindings.size());
  for (const auto& s : arm.m_Bindings) {
    w.WriteString(s);
  }
  w.WriteVarUint(arm.m_FieldIndices.size());
  for (const size_t idx : arm.m_FieldIndices) {
    w.WriteVarUint(idx);
  }
  w.WriteVarUint(arm.m_Symbols.size());
  for (const int sym : arm.m_Symbols) {
    w.WriteVarInt(sym);
  }
  w.WriteVarUint(arm.m_Types.size());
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
  w.WriteVarUint(arm.m_Values.size());
  for (const auto& vp : arm.m_Values) {
    WriteMatchValuePattern(vp);
  }
  w.WriteBool(arm.m_Pattern != nullptr);
  if (arm.m_Pattern) {
    WriteMatchPattern(*arm.m_Pattern);
  }
  w.WriteVarUint(arm.m_PayloadPatterns.size());
  for (const auto& pp : arm.m_PayloadPatterns) {
    w.WriteBool(pp != nullptr);
    if (pp) {
      WriteMatchPattern(*pp);
    }
  }
  w.WriteVarUint(arm.m_OrGroup);
  w.WriteVarUint(arm.m_Alternatives.size());
  for (const auto& alt : arm.m_Alternatives) {
    w.WriteSpan(alt.m_Span);
    w.WriteString(alt.m_Variant);
    w.WriteVarUint(alt.m_Fields.size());
    for (const auto& f : alt.m_Fields) {
      w.WriteString(f);
    }
    w.WriteVarUint(alt.m_Bindings.size());
    for (const auto& b : alt.m_Bindings) {
      w.WriteString(b);
    }
    w.WriteVarUint(alt.m_PayloadPatterns.size());
    for (const auto& pp : alt.m_PayloadPatterns) {
      w.WriteBool(pp != nullptr);
      if (pp) {
        WriteMatchPattern(*pp);
      }
    }
    w.WriteBool(alt.m_Positional);
  }
  w.WriteVarUint(arm.m_FieldPaths.size());
  for (const auto& fp : arm.m_FieldPaths) {
    w.WriteVarUint(fp.size());
    for (const size_t step : fp) {
      w.WriteVarUint(step);
    }
  }
  w.WriteVarUint(arm.m_FieldTests.size());
  for (const auto& ft : arm.m_FieldTests) {
    w.WriteVarUint(ft.m_Path.size());
    for (const size_t step : ft.m_Path) {
      w.WriteVarUint(step);
    }
    w.WriteVarUint(ft.m_Ranges.size());
    for (const auto& r : ft.m_Ranges) {
      w.WriteWide(r.m_Low);
      w.WriteWide(r.m_High);
    }
    WriteType(ft.m_Type);
    w.WriteBool(ft.m_IsBool);
    w.WriteBool(ft.m_BoolVal);
    w.WriteSpan(ft.m_Span);
    w.WriteBool(ft.m_IsTag);
    w.WriteVarUint(ft.m_Tag);
  }
  w.WriteVarUint(arm.m_DropPaths.size());
  for (const auto& [dp, dt] : arm.m_DropPaths) {
    w.WriteVarUint(dp.size());
    for (const size_t step : dp) {
      w.WriteVarUint(step);
    }
    WriteType(dt);
  }
  WriteOptExpr(arm.m_Guard.Get());
  WriteOptExpr(arm.m_Expr.Get());
  WriteOptStmt(arm.m_Body.Get());
  WriteTargetPreds(arm.m_TargetConditions);
}

void AstWriter::WriteExpr(const Expr& e) {
  w.WriteU8(static_cast<uint8_t>(e.m_Kind));
  w.WriteU8(static_cast<uint8_t>(e.m_Literal));
  w.WriteSpan(e.m_Span);
  w.WriteString(e.m_Text);
  uint32_t flags = 0;
  if (e.m_Parenthesized) {
    flags |= (1u << 0);
  }
  if (e.m_RawValueRead) {
    flags |= (1u << 1);
  }
  if (e.m_RangeIndex) {
    flags |= (1u << 2);
  }
  if (e.m_RestDefaults) {
    flags |= (1u << 3);
  }
  if (e.m_TypeArgsOnType) {
    flags |= (1u << 4);
  }
  if (e.m_SelfSpelled) {
    flags |= (1u << 5);
  }
  if (e.m_ParamsPack) {
    flags |= (1u << 6);
  }
  if (e.m_BorrowCarried) {
    flags |= (1u << 7);
  }
  if (e.m_IsPlace) {
    flags |= (1u << 8);
  }
  if (e.m_MutablePlace) {
    flags |= (1u << 9);
  }
  if (e.m_RedundantCast) {
    flags |= (1u << 11);
  }
  if (e.m_UnionMember) {
    flags |= (1u << 12);
  }
  if (e.m_Terminates) {
    flags |= (1u << 13);
  }
  if (e.m_StatementMatch) {
    flags |= (1u << 14);
  }
  if (e.m_OperandsFirst) {
    flags |= (1u << 15);
  }
  if (e.m_FreshLoan) {
    flags |= (1u << 16);
  }
  if (e.m_CarriedView) {
    flags |= (1u << 17);
  }
  if (e.m_StoreResult) {
    flags |= (1u << 18);
  }
  if (e.m_ScopedSpawn) {
    flags |= (1u << 19);
  }
  if (e.m_Interpolation) {
    flags |= (1u << 20);
  }
  if (e.m_Prechecked) {
    flags |= (1u << 21);
  }
  if (e.m_ResultConstructor) {
    flags |= (1u << 22);
  }
  if (e.m_LayoutQuery) {
    flags |= (1u << 23);
  }
  if (e.m_EmbedPending) {
    flags |= (1u << 24);
  }
  if (e.m_MovesOpaqueInputs) {
    flags |= (1u << 25);
  }
  if (e.m_Autoref) {
    flags |= (1u << 26);
  }
  // Optional-section presence bits in top bits / second mask to keep common
  // Exprs tiny:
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
  if (e.m_InstanceCall) {
    ext |= (1u << 9);
  }
  if (e.m_BoundInterface || e.m_DynInterface || e.m_DynSlotCalls ||
      e.m_BoundArguments) {
    ext |= (1u << 10);
  }
  if (e.m_BorrowSource || !e.m_BorrowField.empty() || e.m_BorrowSourcesMore ||
      e.m_StoreInto) {
    ext |= (1u << 11);
  }
  if (e.m_PackedAlign != 0 || e.m_BitWidth != 0 || e.m_TreeDepth != 1 ||
      e.m_ModuleSegments != 0) {
    ext |= (1u << 12);
  }
  if (!e.m_FieldNames.empty() || !e.m_FieldIndices.empty()) {
    ext |= (1u << 13);
  }
  w.WriteVarUint(flags);
  w.WriteU16(ext);
  WriteType(e.m_Type);
  if (ext & (1u << 0)) {
    w.WriteVarUint(e.m_Args.size());
    for (const auto& a : e.m_Args) {
      WriteOptExpr(a.Get());
    }
  }
  if (ext & (1u << 1)) {
    w.WriteVarUint(e.m_Arms.size());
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
    w.WriteWide(*e.m_Constant);
  }
  if (ext & (1u << 5)) {
    w.WriteF64(*e.m_FloatingConstant);
  }
  if (ext & (1u << 6)) {
    w.LocalSym(e.m_Symbol);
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
    WriteInstanceCall(*e.m_InstanceCall);
  }
  if (ext & (1u << 10)) {
    WriteIfaceRef(e.m_BoundInterface);
    WriteIfaceRef(e.m_DynInterface);
    w.WriteBool(e.m_DynSlotCalls != nullptr);
    if (e.m_DynSlotCalls) {
      w.WriteVarUint(e.m_DynSlotCalls->size());
      for (const auto& sc : *e.m_DynSlotCalls) {
        w.WriteBool(sc != nullptr);
        if (sc) {
          WriteInstanceCall(*sc);
        }
      }
    }
    w.WriteBool(e.m_BoundArguments != nullptr);
    if (e.m_BoundArguments) {
      w.WriteVarUint(e.m_BoundArguments->size());
      for (const auto& ba : *e.m_BoundArguments) {
        WriteType(ba);
      }
    }
  }
  if (ext & (1u << 11)) {
    w.WriteBool(e.m_BorrowSource.has_value());
    if (e.m_BorrowSource) {
      w.WriteVarUint(*e.m_BorrowSource);
    }
    w.WriteVarUint(e.m_BorrowField.size());
    for (const size_t bf : e.m_BorrowField) {
      w.WriteVarUint(bf);
    }
    w.WriteBool(e.m_BorrowSourcesMore != nullptr);
    if (e.m_BorrowSourcesMore) {
      w.WriteVarUint(e.m_BorrowSourcesMore->size());
      for (const size_t bs : *e.m_BorrowSourcesMore) {
        w.WriteVarUint(bs);
      }
    }
    WriteStorePlan(e.m_StoreInto);
  }
  if (ext & (1u << 12)) {
    w.WriteVarUint(e.m_PackedAlign);
    w.WriteVarUint(e.m_BitWidth);
    w.WriteVarUint(e.m_TreeDepth);
    w.WriteVarUint(e.m_ModuleSegments);
  }
  if (ext & (1u << 13)) {
    w.WriteVarUint(e.m_FieldNames.size());
    for (const auto& fn : e.m_FieldNames) {
      w.WriteString(fn);
    }
    w.WriteVarUint(e.m_FieldIndices.size());
    for (const size_t fi : e.m_FieldIndices) {
      w.WriteVarUint(fi);
    }
  }
}

void AstWriter::WriteOptStmt(const Stmt* s) {
  w.WriteBool(s != nullptr);
  if (s) {
    WriteStmt(*s);
  }
}

void AstWriter::WriteStmt(const Stmt& s) {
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
  w.WriteU16(flags);
  w.WriteSpan(s.m_Span);
  w.LocalSym(s.m_Symbol);
  w.WriteVarInt(s.m_LoopDepth);
  w.WriteString(s.m_Name);
  if (flags & (1u << 13)) {
    w.WriteString(s.m_Op);
    w.WriteString(s.m_Label);
  }
  if (s.m_Destructure) {
    const auto& d = *s.m_Destructure;
    WriteType(d.m_Type);
    w.WriteVarUint(d.m_Fields.size());
    for (const auto& x : d.m_Fields) {
      w.WriteString(x);
    }
    w.WriteVarUint(d.m_Names.size());
    for (const auto& x : d.m_Names) {
      w.WriteString(x);
    }
    w.WriteVarUint(d.m_Spans.size());
    for (const auto& x : d.m_Spans) {
      w.WriteSpan(x);
    }
    w.WriteVarUint(d.m_Indices.size());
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
    w.WriteVarUint(cf.m_PrefixTypes.size());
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
  w.WriteVarUint(s.m_Statements.size());
  for (const auto& st : s.m_Statements) {
    WriteOptStmt(st.Get());
  }
  WriteOptStmt(s.m_Body.Get());
  WriteOptStmt(s.m_Otherwise.Get());
  WriteOptStmt(s.m_Init.Get());
  WriteOptStmt(s.m_Increment.Get());
}

}  // namespace Agni::snapshot_internal
