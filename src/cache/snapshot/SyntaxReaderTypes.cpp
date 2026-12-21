#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "cache/snapshot/SyntaxTraits.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace Agni::syntax_codec_internal {

void AstDecoder::ReadTargetPred(TargetPredicate& p) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  const uint8_t kind_raw = r.ReadU8();
  if (r.failed_ || kind_raw > static_cast<uint8_t>(TargetPredicate::Kind::Not)) {
    r.Fail();
    return;
  }
  p.m_Kind = static_cast<TargetPredicate::Kind>(kind_raw);
  p.m_Predicate = r.ReadString();
  p.m_Value = r.ReadString();
  p.m_Span = r.ReadSpan();
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.m_Children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(p.m_Children[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstDecoder::ReadTargetPreds(std::vector<TargetPredicate>& out) {
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  out.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(out[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstDecoder::ReadBuiltinAnn(BuiltinAnnotation& a) {
  a.m_Space = r.ReadString();
  a.m_Name = r.ReadString();
  if (r.ReadBool()) {
    a.m_Number = r.ReadVarUint();
  } else {
    a.m_Number.reset();
  }
  if (r.ReadBool()) {
    a.m_Text = r.ReadString();
  } else {
    a.m_Text.reset();
  }
  a.m_Span = r.ReadSpan();
  const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  a.m_MoreTexts.resize(mn);
  for (size_t i = 0; i < mn; ++i) {
    a.m_MoreTexts[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    a.m_Constant = r.ReadString();
  } else {
    a.m_Constant.reset();
  }
  a.m_ConstantSpan = r.ReadSpan();
}

void AstDecoder::ReadBuiltinAnns(std::vector<BuiltinAnnotation>& out) {
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  out.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadBuiltinAnn(out[i]);
    if (r.failed_) {
      return;
    }
  }
}

std::shared_ptr<Expr> AstDecoder::ReadSharedExpr() {
  const AstArenaPauseGuard pause;
  auto e = std::make_shared<Expr>();
  ReadExpr(*e);
  if (r.failed_) {
    return nullptr;
  }
  return e;
}

void AstDecoder::ReadUserAnn(UserAnnotation& u) {
  u.m_Path = r.ReadString();
  const size_t sn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  u.m_SegmentSpans.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    u.m_SegmentSpans[i] = r.ReadSpan();
  }
  u.m_PathSpan = r.ReadSpan();
  u.m_Span = r.ReadSpan();
  if (r.ReadBool()) {
    u.m_Init = ReadSharedExpr();
  } else {
    u.m_Init.reset();
  }
  u.m_ResolvedStruct = r.ReadString();
  u.m_CanonicalValue = r.ReadString();
  u.m_DisplayValue = r.ReadString();
  if (r.ReadBool()) {
    u.m_Evaluated = ReadSharedExpr();
  } else {
    u.m_Evaluated.reset();
  }
}

void AstDecoder::ReadUserAnns(std::vector<UserAnnotation>& out) {
  const size_t n = r.Count(kAstCodecMaxVecItems, 8);
  if (r.failed_) {
    return;
  }
  out.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadUserAnn(out[i]);
    if (r.failed_) {
      return;
    }
  }
}

std::shared_ptr<const TypeArguments> AstDecoder::ReadTypeArgs() {
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return nullptr;
  }
  auto out = std::make_shared<TypeArguments>(n);
  for (size_t i = 0; i < n; ++i) {
    auto& a = (*out)[i];
    ReadType(a.m_Type);
    if (r.ReadBool()) {
      a.m_Value = ReadSharedExpr();
    }
    a.m_Span = r.ReadSpan();
    a.m_Resolved = r.ReadBool();
    if (r.failed_) {
      return nullptr;
    }
  }
  return out;
}

void AstDecoder::ReadType(Type& t) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  const uint16_t flags = r.ReadU16();
  if (r.failed_) {
    return;
  }
  const uint8_t form_raw = static_cast<uint8_t>(flags & 0x0Fu);
  if (form_raw > static_cast<uint8_t>(Type::Form::Tuple)) {
    r.Fail();
    return;
  }
  t.m_Form = static_cast<Type::Form>(form_raw);
  t.m_SelfSpelled = (flags & (1u << 4)) != 0;
  t.m_Name = r.ReadTypeName();
  if (flags & (1u << 14)) {
    t.m_ParameterScope = r.ReadString();
  }
  t.m_Length = (flags & (1u << 5)) != 0 ? r.ReadVarUint() : 0;
  if (flags & (1u << 6)) {
    t.m_LengthText = r.ReadString();
  }
  if (flags & (1u << 7)) {
    t.m_Spelling = r.ReadString();
  }
  if (flags & (1u << 8)) {
    t.m_LengthExpr = ReadSharedExpr();
  }
  if (flags & (1u << 9)) {
    auto el = std::make_shared<Type>();
    ReadType(*el);
    t.m_Element = std::move(el);
  }
  if (flags & (1u << 10)) {
    auto er = std::make_shared<Type>();
    ReadType(*er);
    t.m_Error = std::move(er);
  }
  if (flags & (1u << 11)) {
    const uint64_t packed = r.ReadVarUint();
    if (r.failed_ ||
        (packed >> 20u) > static_cast<uint64_t>(LiteralRole::WText)) {
      r.Fail();
      return;
    }
    t.m_Traits = std::make_shared<TypeTraits>(
        UnpackTraits(static_cast<uint32_t>(packed)));
  }
  if (flags & (1u << 12)) {
    t.m_Args = ReadTypeArgs();
  }
  if (flags & (1u << 13)) {
    const size_t pn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ps = std::make_shared<std::vector<Type>>(pn);
    for (size_t i = 0; i < pn; ++i) {
      ReadType((*ps)[i]);
      if (r.failed_) {
        return;
      }
    }
    t.m_Params = std::move(ps);
  }
}

void AstDecoder::ReadOptType(OptionalType& ot) {
  if (r.ReadBool()) {
    Type t;
    ReadType(t);
    ot = std::move(t);
  } else {
    ot.Reset();
  }
}

void AstDecoder::ReadGenericParam(GenericParam& g) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  g.m_Name = r.ReadString();
  g.m_Span = r.ReadSpan();
  const size_t bn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_Bounds.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    g.m_Bounds[i] = r.ReadString();
  }
  ReadOptType(g.m_ConstType);
  const uint32_t flags = r.ReadU32();
  g.m_Linear = (flags & (1u << 0)) != 0;
  g.m_Ref = (flags & (1u << 1)) != 0;
  g.m_CopyBound = (flags & (1u << 2)) != 0;
  g.m_LinearBound = (flags & (1u << 3)) != 0;
  g.m_PlainBound = (flags & (1u << 4)) != 0;
  g.m_ShareBound = (flags & (1u << 5)) != 0;
  g.m_TransferBound = (flags & (1u << 6)) != 0;
  g.m_ReloadSafeBound = (flags & (1u << 7)) != 0;
  g.m_RecordBound = (flags & (1u << 8)) != 0;
  g.m_EnumBound = (flags & (1u << 9)) != 0;
  g.m_FnBoundMutable = (flags & (1u << 10)) != 0;
  g.m_FnBoundOnce = (flags & (1u << 11)) != 0;
  g.m_RequiresResultFree = (flags & (1u << 12)) != 0;
  g.m_RequiresSharedBorrows = (flags & (1u << 13)) != 0;
  g.m_NoDropBound = (flags & (1u << 14)) != 0;
  g.m_OwnedBound = (flags & (1u << 15)) != 0;
  g.m_FnBoundLending = (flags & (1u << 16)) != 0;
  ReadOptType(g.m_DefaultType);
  ReadType(g.m_Type);
  const size_t ban = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_BoundArgs.resize(ban);
  for (size_t i = 0; i < ban; ++i) {
    if (r.ReadBool()) {
      g.m_BoundArgs[i] = ReadTypeArgs();
    }
  }
  const size_t ian = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_InterfaceArgs.resize(ian);
  for (size_t i = 0; i < ian; ++i) {
    const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    g.m_InterfaceArgs[i].resize(tn);
    for (size_t j = 0; j < tn; ++j) {
      ReadType(g.m_InterfaceArgs[i][j]);
    }
  }
  ReadOptType(g.m_FnBound);
  ReadOptType(g.m_FnSignature);
  const size_t pn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  g.m_Projections.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    ReadGenericParam(g.m_Projections[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstDecoder::ReadGenericParams(std::vector<GenericParam>& out) {
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  out.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadGenericParam(out[i]);
    if (r.failed_) {
      return;
    }
  }
}

}  // namespace Agni::syntax_codec_internal
