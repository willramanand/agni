#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/syntax_codec.h"
#include "cache/snapshot/syntax_traits.h"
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
  if (r.failed_ || kind_raw > static_cast<uint8_t>(TargetPredicate::Not)) {
    r.Fail();
    return;
  }
  p.kind = static_cast<TargetPredicate::Kind>(kind_raw);
  p.predicate = r.ReadString();
  p.value = r.ReadString();
  p.span = r.ReadSpan();
  const size_t n = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(p.children[i]);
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
  a.space = r.ReadString();
  a.name = r.ReadString();
  if (r.ReadBool()) {
    a.number = r.ReadVarUint();
  } else {
    a.number.reset();
  }
  if (r.ReadBool()) {
    a.text = r.ReadString();
  } else {
    a.text.reset();
  }
  a.span = r.ReadSpan();
  const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  a.more_texts.resize(mn);
  for (size_t i = 0; i < mn; ++i) {
    a.more_texts[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    a.constant = r.ReadString();
  } else {
    a.constant.reset();
  }
  a.constant_span = r.ReadSpan();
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
  u.path = r.ReadString();
  const size_t sn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  u.segment_spans.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    u.segment_spans[i] = r.ReadSpan();
  }
  u.path_span = r.ReadSpan();
  u.span = r.ReadSpan();
  if (r.ReadBool()) {
    u.init = ReadSharedExpr();
  } else {
    u.init.reset();
  }
  u.resolved_struct = r.ReadString();
  u.canonical_value = r.ReadString();
  u.display_value = r.ReadString();
  if (r.ReadBool()) {
    u.evaluated = ReadSharedExpr();
  } else {
    u.evaluated.reset();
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
    ReadType(a.type);
    if (r.ReadBool()) {
      a.value = ReadSharedExpr();
    }
    a.span = r.ReadSpan();
    a.resolved = r.ReadBool();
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
  if (form_raw > static_cast<uint8_t>(Type::Tuple)) {
    r.Fail();
    return;
  }
  t.form = static_cast<Type::Form>(form_raw);
  t.self_spelled = (flags & (1u << 4)) != 0;
  t.name = r.ReadTypeName();
  if (flags & (1u << 14)) {
    t.parameter_scope = r.ReadString();
  }
  t.length = (flags & (1u << 5)) != 0 ? r.ReadVarUint() : 0;
  if (flags & (1u << 6)) {
    t.length_text = r.ReadString();
  }
  if (flags & (1u << 7)) {
    t.spelling = r.ReadString();
  }
  if (flags & (1u << 8)) {
    t.length_expr = ReadSharedExpr();
  }
  if (flags & (1u << 9)) {
    auto el = std::make_shared<Type>();
    ReadType(*el);
    t.element = std::move(el);
  }
  if (flags & (1u << 10)) {
    auto er = std::make_shared<Type>();
    ReadType(*er);
    t.error = std::move(er);
  }
  if (flags & (1u << 11)) {
    const uint64_t packed = r.ReadVarUint();
    if (r.failed_ ||
        (packed >> 20u) > static_cast<uint64_t>(LiteralRole::WText)) {
      r.Fail();
      return;
    }
    t.traits = std::make_shared<TypeTraits>(
        UnpackTraits(static_cast<uint32_t>(packed)));
  }
  if (flags & (1u << 12)) {
    t.args = ReadTypeArgs();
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
    t.params = std::move(ps);
  }
}

void AstDecoder::ReadOptType(OptionalType& ot) {
  if (r.ReadBool()) {
    Type t;
    ReadType(t);
    ot = std::move(t);
  } else {
    ot.reset();
  }
}

void AstDecoder::ReadGenericParam(GenericParam& g) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  g.name = r.ReadString();
  g.span = r.ReadSpan();
  const size_t bn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.bounds.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    g.bounds[i] = r.ReadString();
  }
  ReadOptType(g.const_type);
  const uint32_t flags = r.ReadU32();
  g.linear = (flags & (1u << 0)) != 0;
  g.ref = (flags & (1u << 1)) != 0;
  g.copy_bound = (flags & (1u << 2)) != 0;
  g.linear_bound = (flags & (1u << 3)) != 0;
  g.plain_bound = (flags & (1u << 4)) != 0;
  g.share_bound = (flags & (1u << 5)) != 0;
  g.transfer_bound = (flags & (1u << 6)) != 0;
  g.reload_safe_bound = (flags & (1u << 7)) != 0;
  g.record_bound = (flags & (1u << 8)) != 0;
  g.enum_bound = (flags & (1u << 9)) != 0;
  g.fn_bound_mutable = (flags & (1u << 10)) != 0;
  g.fn_bound_once = (flags & (1u << 11)) != 0;
  g.requires_result_free = (flags & (1u << 12)) != 0;
  g.requires_shared_borrows = (flags & (1u << 13)) != 0;
  g.no_drop_bound = (flags & (1u << 14)) != 0;
  g.owned_bound = (flags & (1u << 15)) != 0;
  g.fn_bound_lending = (flags & (1u << 16)) != 0;
  ReadOptType(g.default_type);
  ReadType(g.type);
  const size_t ban = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.bound_args.resize(ban);
  for (size_t i = 0; i < ban; ++i) {
    if (r.ReadBool()) {
      g.bound_args[i] = ReadTypeArgs();
    }
  }
  const size_t ian = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.interface_args.resize(ian);
  for (size_t i = 0; i < ian; ++i) {
    const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    g.interface_args[i].resize(tn);
    for (size_t j = 0; j < tn; ++j) {
      ReadType(g.interface_args[i][j]);
    }
  }
  ReadOptType(g.fn_bound);
  ReadOptType(g.fn_signature);
  const size_t pn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  g.projections.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    ReadGenericParam(g.projections[i]);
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
