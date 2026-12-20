#include "cache/snapshot/model_writer.h"

#include <cstdint>
#include <vector>

#include "cache/snapshot/binary.h"
#include "model/Annotation.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteTargetPred(const TargetPredicate& p) {
  w.WriteU8(static_cast<uint8_t>(p.kind));
  w.WriteString(p.predicate);
  w.WriteString(p.value);
  w.WriteSpan(p.span);
  w.WriteVarUint(p.children.size());
  for (const auto& c : p.children) {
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
  w.WriteVarUint(a.more_texts.size());
  for (const auto& mt : a.more_texts) {
    w.WriteString(mt);
  }
  w.WriteBool(a.constant.has_value());
  if (a.constant) {
    w.WriteString(*a.constant);
  }
  w.WriteSpan(a.constant_span);
}

void AstWriter::WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v) {
  w.WriteVarUint(v.size());
  for (const auto& a : v) {
    WriteBuiltinAnn(a);
  }
}

void AstWriter::WriteUserAnn(const UserAnnotation& u) {
  w.WriteString(u.path);
  w.WriteVarUint(u.segment_spans.size());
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

void AstWriter::WriteUserAnns(const std::vector<UserAnnotation>& v) {
  w.WriteVarUint(v.size());
  for (const auto& u : v) {
    WriteUserAnn(u);
  }
}

void AstWriter::WriteTypeArg(const TypeArgument& a) {
  WriteType(a.type);
  WriteOptExpr(a.value.get());
  w.WriteSpan(a.span);
  w.WriteBool(a.resolved);
}

void AstWriter::WriteTypeArgs(const TypeArguments& args) {
  w.WriteVarUint(args.size());
  for (const auto& a : args) {
    WriteTypeArg(a);
  }
}

void AstWriter::WriteType(const Type& t) {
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
    w.WriteVarUint(t.params->size());
    for (const auto& p : *t.params) {
      WriteType(p);
    }
  }
}

void AstWriter::WriteOptType(const OptionalType& ot) {
  w.WriteBool(ot.has_value());
  if (ot) {
    WriteType(*ot);
  }
}

void AstWriter::WriteGenericParam(const GenericParam& g) {
  w.WriteString(g.name);
  w.WriteSpan(g.span);
  w.WriteVarUint(g.bounds.size());
  for (const auto& b : g.bounds) {
    w.WriteString(b);
  }
  WriteOptType(g.const_type);
  WriteOptType(g.default_type);
  WriteType(g.type);
  w.WriteVarUint(g.interfaces.size());
  for (const auto& [u, iface] : g.interfaces) {
    (void)u;
    WriteIfaceRef(iface);
  }
  uint16_t flags = 0;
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
  if (g.requires_value) {
    flags |= (1u << 14);
  }
  if (g.fn_bound_lending) {
    flags |= (1u << 15);
  }
  w.WriteU16(flags);
  if (g.requires_value) {
    WriteUnitRef(g.requires_value->unit);
    w.WriteSpan(g.requires_value->span);
    w.WriteU8(g.requires_value->kind);
  }
  w.WriteVarUint(g.bound_args.size());
  for (const auto& ba : g.bound_args) {
    w.WriteBool(ba != nullptr);
    if (ba) {
      WriteTypeArgs(*ba);
    }
  }
  w.WriteVarUint(g.interface_args.size());
  for (const auto& ia : g.interface_args) {
    w.WriteVarUint(ia.size());
    for (const auto& t : ia) {
      WriteType(t);
    }
  }
  WriteOptType(g.fn_bound);
  WriteOptType(g.fn_signature);
  w.WriteVarUint(g.result_members.size());
  for (const auto& member : g.result_members) {
    w.WriteString(member.name);
    // A new ref tag keeps v10's ordinary edges unchanged. Older
    // readers reject unknown tags before decoding a target.
    if (member.wrapper) {
      w.WriteU8(4);
    }
    WriteFnRef(member.target);
    if (member.target) {
      w.WriteVarUint(member.parameter);
      if (member.wrapper) {
        WriteType(*member.wrapper);
      }
    }
  }
  w.WriteVarUint(g.projections.size());
  for (const auto& proj : g.projections) {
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
    w.WriteVarUint(si.dest);
    uint8_t flags = 0;
    if (si.exact) {
      flags |= 1u;
    }
    if (si.whole) {
      flags |= 2u;
    }
    if (si.opaque) {
      flags |= 4u;
    }
    w.WriteU8(flags);
    w.WriteVarUint(si.sources.size());
    for (const auto& src : si.sources) {
      w.WriteVarUint(src.index);
      w.WriteU8(static_cast<uint8_t>(src.kind));
    }
  }
}

void AstWriter::WriteInstanceCall(const InstanceCall& ic) {
  WriteFnRef(ic.generic);
  w.WriteVarUint(ic.args.size());
  for (const auto& a : ic.args) {
    WriteType(a);
  }
}

}  // namespace Agni::snapshot_internal
