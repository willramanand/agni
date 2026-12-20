#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <vector>

#include "cache/snapshot/syntax_traits.h"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteTargetPred(const TargetPredicate& p) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.WriteU8(static_cast<uint8_t>(p.kind));
  w.WriteString(p.predicate);
  w.WriteString(p.value);
  w.WriteSpan(p.span);
  w.VecSize(p.children.size());
  for (const auto& c : p.children) {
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
  w.WriteString(a.space);
  w.WriteString(a.name);
  w.WriteBool(a.number.has_value());
  if (a.number) {
    w.WriteVarUint(*a.number);
  }
  w.WriteBool(a.text.has_value());
  if (a.text) {
    w.WriteString(*a.text);
  }
  w.WriteSpan(a.span);
  w.VecSize(a.more_texts.size());
  for (const auto& mt : a.more_texts) {
    w.WriteString(mt);
  }
  w.WriteBool(a.constant.has_value());
  if (a.constant) {
    w.WriteString(*a.constant);
  }
  w.WriteSpan(a.constant_span);
}

void AstEncoder::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v) {
  w.VecSize(v.size());
  for (const auto& a : v) {
    WriteBuiltinAnn(a);
  }
}

void AstEncoder::WriteUserAnn(const UserAnnotation& u) {
  w.WriteString(u.path);
  w.VecSize(u.segment_spans.size());
  for (const auto& s : u.segment_spans) {
    w.WriteSpan(s);
  }
  w.WriteSpan(u.path_span);
  w.WriteSpan(u.span);
  WriteOptExpr(u.init.get());
  w.WriteString(u.resolved_struct);
  w.WriteString(u.canonical_value);
  w.WriteString(u.display_value);
  WriteOptExpr(u.evaluated.get());
}

void AstEncoder::WriteUserAnns(const std::vector<UserAnnotation>& v) {
  w.VecSize(v.size());
  for (const auto& u : v) {
    WriteUserAnn(u);
  }
}

void AstEncoder::WriteTypeArg(const TypeArgument& a) {
  WriteType(a.type);
  WriteOptExpr(a.value.get());
  w.WriteSpan(a.span);
  w.WriteBool(a.resolved);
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
  uint16_t flags = static_cast<uint16_t>(t.form) & 0x0Fu;
  if (t.self_spelled) {
    flags |= (1u << 4);
  }
  if (t.length != 0) {
    flags |= (1u << 5);
  }
  if (!t.length_text.Empty()) {
    flags |= (1u << 6);
  }
  if (!t.spelling.Empty()) {
    flags |= (1u << 7);
  }
  if (t.length_expr) {
    flags |= (1u << 8);
  }
  if (t.element) {
    flags |= (1u << 9);
  }
  if (t.error) {
    flags |= (1u << 10);
  }
  if (t.traits) {
    flags |= (1u << 11);
  }
  if (t.args) {
    flags |= (1u << 12);
  }
  if (t.params) {
    flags |= (1u << 13);
  }
  if (!t.parameter_scope.Empty()) {
    flags |= (1u << 14);
  }
  w.WriteU16(flags);
  w.WriteString(t.name.str());
  if (!t.parameter_scope.Empty()) {
    w.WriteString(t.parameter_scope);
  }
  if (t.length != 0) {
    w.WriteVarUint(t.length);
  }
  if (!t.length_text.Empty()) {
    w.WriteString(t.length_text);
  }
  if (!t.spelling.Empty()) {
    w.WriteString(t.spelling);
  }
  if (t.length_expr) {
    WriteExpr(*t.length_expr);
  }
  if (t.element) {
    WriteType(*t.element);
  }
  if (t.error) {
    WriteType(*t.error);
  }
  if (t.traits) {
    w.WriteVarUint(PackTraits(*t.traits));
  }
  if (t.args) {
    WriteTypeArgs(*t.args);
  }
  if (t.params) {
    w.VecSize(t.params->size());
    for (const auto& p : *t.params) {
      WriteType(p);
    }
  }
}

void AstEncoder::WriteOptType(const OptionalType& ot) {
  w.WriteBool(ot.has_value());
  if (ot) {
    WriteType(*ot);
  }
}

void AstEncoder::WriteGenericParam(const GenericParam& g) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.WriteString(g.name);
  w.WriteSpan(g.span);
  w.VecSize(g.bounds.size());
  for (const auto& b : g.bounds) {
    w.WriteString(b);
  }
  WriteOptType(g.const_type);
  uint32_t flags = 0;
  if (g.linear) {
    flags |= (1u << 0);
  }
  if (g.ref) {
    flags |= (1u << 1);
  }
  if (g.copy_bound) {
    flags |= (1u << 2);
  }
  if (g.linear_bound) {
    flags |= (1u << 3);
  }
  if (g.plain_bound) {
    flags |= (1u << 4);
  }
  if (g.share_bound) {
    flags |= (1u << 5);
  }
  if (g.transfer_bound) {
    flags |= (1u << 6);
  }
  if (g.reload_safe_bound) {
    flags |= (1u << 7);
  }
  if (g.record_bound) {
    flags |= (1u << 8);
  }
  if (g.enum_bound) {
    flags |= (1u << 9);
  }
  if (g.fn_bound_mutable) {
    flags |= (1u << 10);
  }
  if (g.fn_bound_once) {
    flags |= (1u << 11);
  }
  if (g.requires_result_free) {
    flags |= (1u << 12);
  }
  if (g.requires_shared_borrows) {
    flags |= (1u << 13);
  }
  if (g.no_drop_bound) {
    flags |= (1u << 14);
  }
  if (g.owned_bound) {
    flags |= (1u << 15);
  }
  if (g.fn_bound_lending) {
    flags |= (1u << 16);
  }
  w.WriteU32(flags);
  WriteOptType(g.default_type);
  WriteType(g.type);
  w.VecSize(g.bound_args.size());
  for (const auto& ba : g.bound_args) {
    w.WriteBool(ba != nullptr);
    if (ba) {
      WriteTypeArgs(*ba);
    }
  }
  w.VecSize(g.interface_args.size());
  for (const auto& ia : g.interface_args) {
    w.VecSize(ia.size());
    for (const auto& t : ia) {
      WriteType(t);
    }
  }
  WriteOptType(g.fn_bound);
  WriteOptType(g.fn_signature);
  w.VecSize(g.projections.size());
  for (const auto& proj : g.projections) {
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
