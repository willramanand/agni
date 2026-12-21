#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::syntax_codec_internal {

AstPtr<Expr> AstDecoder::ReadOptExpr() {
  if (!r.ReadBool() || r.failed_) {
    return nullptr;
  }
  auto e = MakeExpr<Expr>();
  ReadExpr(*e);
  return e;
}

AstPtr<Stmt> AstDecoder::ReadOptStmt() {
  if (!r.ReadBool() || r.failed_) {
    return nullptr;
  }
  auto s = MakeStmt<Stmt>();
  ReadStmt(*s);
  return s;
}

void AstDecoder::ReadMatchPattern(MatchPattern& p) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  const uint8_t kind_raw = r.ReadU8();
  if (r.failed_ ||
      kind_raw > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
    r.Fail();
    return;
  }
  p.m_Kind = static_cast<MatchPattern::Kind>(kind_raw);
  p.m_Span = r.ReadSpan();
  p.m_Name = r.ReadString();
  ReadOptType(p.m_StructType);
  const size_t en = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.m_Entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    p.m_Entries[i].m_Key = r.ReadString();
    p.m_Entries[i].m_Span = r.ReadSpan();
    if (r.ReadBool()) {
      p.m_Entries[i].m_Sub = std::make_shared<MatchPattern>();
      ReadMatchPattern(*p.m_Entries[i].m_Sub);
    }
  }
  const size_t vn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.m_Values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    p.m_Values[i].m_Low = ReadOptExpr();
    p.m_Values[i].m_High = ReadOptExpr();
    p.m_Values[i].m_Span = r.ReadSpan();
    p.m_Values[i].m_Exclusive = r.ReadBool();
  }
  p.m_BoolVal = r.ReadBool();
  p.m_Arity = static_cast<size_t>(r.ReadVarUint());
  p.m_Rest = r.ReadBool();
}

void AstDecoder::ReadMatchArm(MatchArm& arm) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.arm_by_id_.push_back(&arm);
  arm.m_Span = r.ReadSpan();
  arm.m_Variant = r.ReadString();
  const size_t fn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.m_Fields.resize(fn);
  for (size_t i = 0; i < fn; ++i) {
    arm.m_Fields[i] = r.ReadString();
  }
  const size_t bn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.m_Bindings.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    arm.m_Bindings[i] = r.ReadString();
  }
  const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.m_FieldIndices.resize(fin);
  for (size_t i = 0; i < fin; ++i) {
    arm.m_FieldIndices[i] = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t sn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.m_Symbols.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    arm.m_Symbols[i] = static_cast<int>(r.ReadVarInt());
  }
  const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  arm.m_Types.resize(tn);
  for (size_t i = 0; i < tn; ++i) {
    ReadType(arm.m_Types[i]);
  }
  arm.m_VariantIndex = static_cast<size_t>(r.ReadVarUint());
  const uint8_t flags = r.ReadU8();
  arm.m_Wildcard = (flags & (1u << 0)) != 0;
  arm.m_Terminates = (flags & (1u << 1)) != 0;
  arm.m_Positional = (flags & (1u << 2)) != 0;
  arm.m_IsStructPattern = (flags & (1u << 3)) != 0;
  const size_t vn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  arm.m_Values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    arm.m_Values[i].m_Low = ReadOptExpr();
    arm.m_Values[i].m_High = ReadOptExpr();
    arm.m_Values[i].m_Span = r.ReadSpan();
    arm.m_Values[i].m_Exclusive = r.ReadBool();
  }
  if (r.ReadBool()) {
    arm.m_Pattern = std::make_shared<MatchPattern>();
    ReadMatchPattern(*arm.m_Pattern);
  }
  const size_t ppn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.m_PayloadPatterns.resize(ppn);
  for (size_t i = 0; i < ppn; ++i) {
    if (r.ReadBool()) {
      arm.m_PayloadPatterns[i] = std::make_shared<MatchPattern>();
      ReadMatchPattern(*arm.m_PayloadPatterns[i]);
    }
  }
  arm.m_OrGroup = static_cast<uint32_t>(r.ReadVarUint());
  const size_t altn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  arm.m_Alternatives.resize(altn);
  for (size_t i = 0; i < altn; ++i) {
    auto& alt = arm.m_Alternatives[i];
    alt.m_Span = r.ReadSpan();
    alt.m_Variant = r.ReadString();
    const size_t afn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.m_Fields.resize(afn);
    for (size_t j = 0; j < afn; ++j) {
      alt.m_Fields[j] = r.ReadString();
    }
    const size_t abn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.m_Bindings.resize(abn);
    for (size_t j = 0; j < abn; ++j) {
      alt.m_Bindings[j] = r.ReadString();
    }
    const size_t apn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.m_PayloadPatterns.resize(apn);
    for (size_t j = 0; j < apn; ++j) {
      if (r.ReadBool()) {
        alt.m_PayloadPatterns[j] = std::make_shared<MatchPattern>();
        ReadMatchPattern(*alt.m_PayloadPatterns[j]);
      }
    }
    alt.m_Positional = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  arm.m_Guard = ReadOptExpr();
  arm.m_Expr = ReadOptExpr();
  arm.m_Body = ReadOptStmt();
  ReadTargetPreds(arm.m_TargetConditions);
}

void AstDecoder::ReadExpr(Expr& e) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.expr_by_id_.push_back(&e);
  const uint8_t kind_raw = r.ReadU8();
  const uint8_t lit_raw = r.ReadU8();
  if (r.failed_ || kind_raw > static_cast<uint8_t>(Expr::Kind::PointerMethod) ||
      lit_raw > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.Fail();
    return;
  }
  e.m_Kind = static_cast<Expr::Kind>(kind_raw);
  e.m_Literal = static_cast<Expr::Literal>(lit_raw);
  e.m_Span = r.ReadSpan();
  e.m_Text = r.ReadString();
  const uint32_t flags = r.ReadU32();
  auto get_bit = [&](unsigned bit) noexcept {
    return (flags & (uint32_t{1} << bit)) != 0;
  };
  e.m_Parenthesized = get_bit(0);
  e.m_RawValueRead = get_bit(1);
  e.m_RangeIndex = get_bit(2);
  e.m_RestDefaults = get_bit(3);
  e.m_TypeArgsOnType = get_bit(4);
  e.m_SelfSpelled = get_bit(5);
  e.m_ParamsPack = get_bit(6);
  e.m_BorrowCarried = get_bit(7);
  e.m_IsPlace = get_bit(8);
  e.m_MutablePlace = get_bit(9);
  e.m_RedundantCast = get_bit(11);
  e.m_UnionMember = get_bit(12);
  e.m_Terminates = get_bit(13);
  e.m_StatementMatch = get_bit(14);
  e.m_OperandsFirst = get_bit(15);
  e.m_FreshLoan = get_bit(16);
  e.m_CarriedView = get_bit(17);
  e.m_StoreResult = get_bit(18);
  e.m_MovesOpaqueInputs = get_bit(19);
  e.m_ScopedSpawn = get_bit(20);
  e.m_Interpolation = get_bit(21);
  e.m_Prechecked = get_bit(22);
  e.m_ResultConstructor = get_bit(23);
  e.m_LayoutQuery = get_bit(24);
  e.m_EmbedPending = get_bit(25);
  e.m_Autoref = get_bit(26);

  const uint16_t ext = r.ReadU16();
  ReadType(e.m_Type);

  if (ext & (1u << 0)) {
    const size_t an = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_Args.reserve(an);
    for (size_t i = 0; i < an; ++i) {
      e.m_Args.push_back(ReadOptExpr());
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 1)) {
    const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_Arms.reserve(mn);
    for (size_t i = 0; i < mn; ++i) {
      if (r.ReadBool()) {
        auto arm = MakeMatchArm<MatchArm>();
        ReadMatchArm(*arm);
        e.m_Arms.push_back(std::move(arm));
      } else {
        e.m_Arms.push_back(nullptr);
      }
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 2)) {
    e.m_Count = ReadSharedExpr();
  }
  if (ext & (1u << 3)) {
    Type ct;
    ReadType(ct);
    e.m_CastType = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.m_Constant = r.ReadWideConst();
  }
  if (ext & (1u << 5)) {
    e.m_FloatingConstant = r.ReadF64();
  }
  if (ext & (1u << 6)) {
    e.m_Symbol = static_cast<int>(r.ReadVarInt());
    e.m_DynSlot = static_cast<int>(r.ReadVarInt());
    e.m_Wrap = static_cast<int>(r.ReadVarInt());
  }
  if (ext & (1u << 7)) {
    e.m_LinkName = r.ReadString();
  }
  if (ext & (1u << 8)) {
    e.m_TypeArgs = ReadTypeArgs();
  }
  if (ext & (1u << 9)) {
    const size_t ban = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>(ban);
    for (size_t i = 0; i < ban; ++i) {
      ReadType((*ba)[i]);
      if (r.failed_) {
        return;
      }
    }
    e.m_BoundArguments = std::move(ba);
  }
  if (ext & (1u << 10)) {
    if (r.ReadBool()) {
      e.m_BorrowSource = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_BorrowField.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.m_BorrowField[i] = static_cast<size_t>(r.ReadVarUint());
    }
    if (r.ReadBool()) {
      const size_t bsmn = r.Count(kAstCodecMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
      for (size_t i = 0; i < bsmn; ++i) {
        (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
      }
      e.m_BorrowSourcesMore = std::move(bsm);
    }
  }
  if (ext & (1u << 11)) {
    e.m_PackedAlign = r.ReadVarUint();
    e.m_BitWidth = r.ReadVarUint();
    e.m_TreeDepth = static_cast<size_t>(r.ReadVarUint());
    e.m_ModuleSegments = static_cast<size_t>(r.ReadVarUint());
  }
  if (ext & (1u << 12)) {
    const size_t fnn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldNames.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.m_FieldNames[i] = r.ReadString();
    }
    const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldIndices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.m_FieldIndices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
}

void AstDecoder::ReadStmt(Stmt& s) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.stmt_by_id_.push_back(&s);
  const uint8_t kind_raw = r.ReadU8();
  if (r.failed_ || kind_raw > static_cast<uint8_t>(Stmt::Kind::ConstFor)) {
    r.Fail();
    return;
  }
  s.m_Kind = static_cast<Stmt::Kind>(kind_raw);
  const uint16_t flags = r.ReadU16();
  s.m_MutableBinding = (flags & (1u << 0)) != 0;
  s.m_ValueFirst = (flags & (1u << 1)) != 0;
  s.m_UnsafeBlock = (flags & (1u << 2)) != 0;
  s.m_IfLetPattern = (flags & (1u << 3)) != 0;
  s.m_RangeFor = (flags & (1u << 4)) != 0;
  s.m_ForIn = (flags & (1u << 5)) != 0;
  s.m_ForExclusive = (flags & (1u << 6)) != 0;
  s.m_ForEnumerate = (flags & (1u << 7)) != 0;
  s.m_DestructurePart = (flags & (1u << 8)) != 0;
  s.m_DestructureEnd = (flags & (1u << 9)) != 0;
  s.m_AsyncLet = (flags & (1u << 14)) != 0;
  s.m_ConsumeSelf = (flags & (1u << 15)) != 0;
  s.m_Span = r.ReadSpan();
  s.m_Symbol = static_cast<int>(r.ReadVarInt());
  s.m_LoopDepth = static_cast<int>(r.ReadVarInt());
  s.m_Name = r.ReadString();
  if (flags & (1u << 13)) {
    s.m_Op = r.ReadString();
    s.m_Label = r.ReadString();
  }
  if (flags & (1u << 10)) {
    auto d = std::make_shared<Stmt::Destructure>();
    ReadType(d->m_Type);
    const size_t fn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->m_Fields[i] = r.ReadString();
    }
    const size_t nn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->m_Names[i] = r.ReadString();
    }
    const size_t sn = r.Count(kAstCodecMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    d->m_Spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->m_Spans[i] = r.ReadSpan();
    }
    const size_t in = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Indices.resize(in);
    for (size_t i = 0; i < in; ++i) {
      d->m_Indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
    d->m_Arity = static_cast<size_t>(r.ReadVarUint());
    d->m_Rest = r.ReadBool();
    d->m_Tuple = r.ReadBool();
    d->m_AllowRef = r.ReadBool();
    s.m_Destructure = std::move(d);
  }
  if (flags & (1u << 11)) {
    auto cf = std::make_shared<Stmt::ConstForInfo>();
    const uint8_t cf_kind = r.ReadU8();
    if (r.failed_ ||
        cf_kind > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.Fail();
      return;
    }
    cf->m_Kind = static_cast<Stmt::ConstForInfo::Kind>(cf_kind);
    cf->m_VarName = r.ReadString();
    cf->m_VarSpan = r.ReadSpan();
    cf->m_ParamName = r.ReadString();
    ReadGenericParams(cf->m_Bounds);
    const size_t ptn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    cf->m_PrefixTypes.resize(ptn);
    for (size_t i = 0; i < ptn; ++i) {
      ReadType(cf->m_PrefixTypes[i]);
    }
    ReadType(cf->m_TargetType);
    ReadType(cf->m_FieldType);
    cf->m_ParentVariantSymbol = static_cast<int>(r.ReadVarInt());
    s.m_ConstFor = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type ann;
    ReadType(ann);
    s.m_Annotation = std::move(ann);
  }
  ReadType(s.m_Type);
  s.m_Expr = ReadOptExpr();
  s.m_Condition = ReadOptExpr();
  s.m_Place = ReadOptExpr();
  const size_t stn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  s.m_Statements.reserve(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.m_Statements.push_back(ReadOptStmt());
    if (r.failed_) {
      return;
    }
  }
  s.m_Body = ReadOptStmt();
  s.m_Otherwise = ReadOptStmt();
  s.m_Init = ReadOptStmt();
  s.m_Increment = ReadOptStmt();
}

}  // namespace Agni::syntax_codec_internal
