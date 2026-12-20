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
  w.WriteU8(static_cast<uint8_t>(p.kind));
  w.WriteSpan(p.span);
  w.WriteString(p.name);
  WriteOptType(p.struct_type);
  w.VecSize(p.entries.size());
  for (const auto& e : p.entries) {
    w.WriteString(e.key);
    w.WriteSpan(e.span);
    w.WriteBool(e.sub != nullptr);
    if (e.sub) {
      WriteMatchPattern(*e.sub);
    }
  }
  w.VecSize(p.values.size());
  for (const auto& vp : p.values) {
    WriteOptExpr(vp.low.get());
    WriteOptExpr(vp.high.get());
    w.WriteSpan(vp.span);
    w.WriteBool(vp.exclusive);
  }
  w.WriteBool(p.bool_val);
  w.WriteVarUint(p.arity);
  w.WriteBool(p.rest);
}

void AstEncoder::WriteMatchArm(const MatchArm& arm) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.RegisterArm(&arm);
  w.WriteSpan(arm.span);
  w.WriteString(arm.variant);
  w.VecSize(arm.fields.size());
  for (const auto& s : arm.fields) {
    w.WriteString(s);
  }
  w.VecSize(arm.bindings.size());
  for (const auto& s : arm.bindings) {
    w.WriteString(s);
  }
  w.VecSize(arm.field_indices.size());
  for (const size_t x : arm.field_indices) {
    w.WriteVarUint(x);
  }
  w.VecSize(arm.symbols.size());
  for (const int x : arm.symbols) {
    w.WriteVarInt(x);
  }
  w.VecSize(arm.types.size());
  for (const auto& t : arm.types) {
    WriteType(t);
  }
  w.WriteVarUint(arm.variant_index);
  uint8_t flags = 0;
  if (arm.wildcard) {
    flags |= (1u << 0);
  }
  if (arm.terminates) {
    flags |= (1u << 1);
  }
  if (arm.positional) {
    flags |= (1u << 2);
  }
  if (arm.is_struct_pattern) {
    flags |= (1u << 3);
  }
  w.WriteU8(flags);
  w.VecSize(arm.values.size());
  for (const auto& vp : arm.values) {
    WriteOptExpr(vp.low.get());
    WriteOptExpr(vp.high.get());
    w.WriteSpan(vp.span);
    w.WriteBool(vp.exclusive);
  }
  w.WriteBool(arm.pattern != nullptr);
  if (arm.pattern) {
    WriteMatchPattern(*arm.pattern);
  }
  w.VecSize(arm.payload_patterns.size());
  for (const auto& pp : arm.payload_patterns) {
    w.WriteBool(pp != nullptr);
    if (pp) {
      WriteMatchPattern(*pp);
    }
  }
  w.WriteVarUint(arm.or_group);
  w.VecSize(arm.alternatives.size());
  for (const auto& alt : arm.alternatives) {
    w.WriteSpan(alt.span);
    w.WriteString(alt.variant);
    w.VecSize(alt.fields.size());
    for (const auto& f : alt.fields) {
      w.WriteString(f);
    }
    w.VecSize(alt.bindings.size());
    for (const auto& b : alt.bindings) {
      w.WriteString(b);
    }
    w.VecSize(alt.payload_patterns.size());
    for (const auto& pp : alt.payload_patterns) {
      w.WriteBool(pp != nullptr);
      if (pp) {
        WriteMatchPattern(*pp);
      }
    }
    w.WriteBool(alt.positional);
  }
  WriteOptExpr(arm.guard.get());
  WriteOptExpr(arm.expr.get());
  WriteOptStmt(arm.body.get());
  WriteTargetPreds(arm.target_conditions);
}

void AstEncoder::WriteExpr(const Expr& e) {
  const CodecWriter::DepthGuard dg(w);
  if (!dg.ok || !w.CountNode()) {
    return;
  }
  w.RegisterExpr(&e);
  w.WriteU8(static_cast<uint8_t>(e.kind));
  w.WriteU8(static_cast<uint8_t>(e.literal));
  w.WriteSpan(e.span);
  w.WriteString(e.text);
  uint32_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, e.parenthesized);
  set_bit(1, e.raw_value_read);
  set_bit(2, e.range_index);
  set_bit(3, e.rest_defaults);
  set_bit(4, e.type_args_on_type);
  set_bit(5, e.self_spelled);
  set_bit(6, e.params_pack);
  set_bit(7, e.borrow_carried);
  set_bit(8, e.is_place);
  set_bit(9, e.mutable_place);
  set_bit(11, e.redundant_cast);
  set_bit(12, e.union_member);
  set_bit(13, e.terminates);
  set_bit(14, e.statement_match);
  set_bit(15, e.operands_first);
  set_bit(16, e.fresh_loan);
  set_bit(17, e.carried_view);
  set_bit(18, e.store_result);
  set_bit(19, e.moves_opaque_inputs);
  set_bit(20, e.scoped_spawn);
  set_bit(21, e.interpolation);
  set_bit(22, e.prechecked);
  set_bit(23, e.result_constructor);
  set_bit(24, e.layout_query);
  set_bit(25, e.embed_pending);
  set_bit(26, e.autoref);
  w.WriteU32(flags);

  uint16_t ext = 0;
  if (!e.args.empty()) {
    ext |= (1u << 0);
  }
  if (!e.arms.empty()) {
    ext |= (1u << 1);
  }
  if (e.count) {
    ext |= (1u << 2);
  }
  if (e.cast_type.present()) {
    ext |= (1u << 3);
  }
  if (e.constant) {
    ext |= (1u << 4);
  }
  if (e.floating_constant) {
    ext |= (1u << 5);
  }
  if (e.symbol != -1 || e.dyn_slot != -1 || e.wrap != -1) {
    ext |= (1u << 6);
  }
  if (!e.link_name.Empty()) {
    ext |= (1u << 7);
  }
  if (e.type_args) {
    ext |= (1u << 8);
  }
  if (e.bound_arguments) {
    ext |= (1u << 9);
  }
  if (e.borrow_source || !e.borrow_field.empty() || e.borrow_sources_more) {
    ext |= (1u << 10);
  }
  if (e.packed_align != 0 || e.bit_width != 0 || e.tree_depth != 1 ||
      e.module_segments != 0) {
    ext |= (1u << 11);
  }
  if (!e.field_names.empty() || !e.field_indices.empty()) {
    ext |= (1u << 12);
  }
  w.WriteU16(ext);
  WriteType(e.type);

  if (ext & (1u << 0)) {
    w.VecSize(e.args.size());
    for (const auto& a : e.args) {
      WriteOptExpr(a.get());
    }
  }
  if (ext & (1u << 1)) {
    w.VecSize(e.arms.size());
    for (const auto& arm : e.arms) {
      w.WriteBool(arm != nullptr);
      if (arm) {
        WriteMatchArm(*arm);
      }
    }
  }
  if (ext & (1u << 2)) {
    WriteExpr(*e.count);
  }
  if (ext & (1u << 3)) {
    WriteType(e.cast_type.get());
  }
  if (ext & (1u << 4)) {
    w.WriteWideConst(e.constant);
  }
  if (ext & (1u << 5)) {
    w.WriteF64(*e.floating_constant);
  }
  if (ext & (1u << 6)) {
    w.WriteVarInt(e.symbol);
    w.WriteVarInt(e.dyn_slot);
    w.WriteVarInt(e.wrap);
  }
  if (ext & (1u << 7)) {
    w.WriteString(e.link_name);
  }
  if (ext & (1u << 8)) {
    WriteTypeArgs(*e.type_args);
  }
  if (ext & (1u << 9)) {
    w.VecSize(e.bound_arguments->size());
    for (const auto& t : *e.bound_arguments) {
      WriteType(t);
    }
  }
  if (ext & (1u << 10)) {
    w.WriteBool(e.borrow_source.has_value());
    if (e.borrow_source) {
      w.WriteVarUint(*e.borrow_source);
    }
    w.VecSize(e.borrow_field.size());
    for (const size_t idx : e.borrow_field) {
      w.WriteVarUint(idx);
    }
    w.WriteBool(e.borrow_sources_more != nullptr);
    if (e.borrow_sources_more) {
      w.VecSize(e.borrow_sources_more->size());
      for (const size_t idx : *e.borrow_sources_more) {
        w.WriteVarUint(idx);
      }
    }
  }
  if (ext & (1u << 11)) {
    w.WriteVarUint(e.packed_align);
    w.WriteVarUint(e.bit_width);
    w.WriteVarUint(e.tree_depth);
    w.WriteVarUint(e.module_segments);
  }
  if (ext & (1u << 12)) {
    w.VecSize(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.WriteString(fn);
    }
    w.VecSize(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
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
  w.WriteU8(static_cast<uint8_t>(s.kind));
  uint16_t flags = 0;
  if (s.mutable_binding) {
    flags |= (1u << 0);
  }
  if (s.value_first) {
    flags |= (1u << 1);
  }
  if (s.unsafe_block) {
    flags |= (1u << 2);
  }
  if (s.if_let_pattern) {
    flags |= (1u << 3);
  }
  if (s.range_for) {
    flags |= (1u << 4);
  }
  if (s.for_in) {
    flags |= (1u << 5);
  }
  if (s.for_exclusive) {
    flags |= (1u << 6);
  }
  if (s.for_enumerate) {
    flags |= (1u << 7);
  }
  if (s.destructure_part) {
    flags |= (1u << 8);
  }
  if (s.destructure_end) {
    flags |= (1u << 9);
  }
  if (s.destructure) {
    flags |= (1u << 10);
  }
  if (s.const_for) {
    flags |= (1u << 11);
  }
  if (s.annotation) {
    flags |= (1u << 12);
  }
  if (!s.op.Empty() || !s.label.Empty()) {
    flags |= (1u << 13);
  }
  if (s.async_let) {
    flags |= (1u << 14);
  }
  if (s.consume_self) {
    flags |= (1u << 15);
  }
  w.WriteU16(flags);
  w.WriteSpan(s.span);
  w.WriteVarInt(s.symbol);
  w.WriteVarInt(s.loop_depth);
  w.WriteString(s.name);
  if (flags & (1u << 13)) {
    w.WriteString(s.op);
    w.WriteString(s.label);
  }
  if (s.destructure) {
    const auto& d = *s.destructure;
    WriteType(d.type);
    w.VecSize(d.fields.size());
    for (const auto& x : d.fields) {
      w.WriteString(x);
    }
    w.VecSize(d.names.size());
    for (const auto& x : d.names) {
      w.WriteString(x);
    }
    w.VecSize(d.spans.size());
    for (const auto& x : d.spans) {
      w.WriteSpan(x);
    }
    w.VecSize(d.indices.size());
    for (const size_t x : d.indices) {
      w.WriteVarUint(x);
    }
    w.WriteVarUint(d.arity);
    w.WriteBool(d.rest);
    w.WriteBool(d.tuple);
    w.WriteBool(d.allow_ref);
  }
  if (s.const_for) {
    const auto& cf = *s.const_for;
    w.WriteU8(static_cast<uint8_t>(cf.kind));
    w.WriteString(cf.var_name);
    w.WriteSpan(cf.var_span);
    w.WriteString(cf.param_name);
    WriteGenericParams(cf.bounds);
    w.VecSize(cf.prefix_types.size());
    for (const auto& pt : cf.prefix_types) {
      WriteType(pt);
    }
    WriteType(cf.target_type);
    WriteType(cf.field_type);
    w.WriteVarInt(cf.parent_variant_symbol);
  }
  if (s.annotation) {
    WriteType(*s.annotation);
  }
  WriteType(s.type);
  WriteOptExpr(s.expr.get());
  WriteOptExpr(s.condition.get());
  WriteOptExpr(s.place.get());
  w.VecSize(s.statements.size());
  for (const auto& st : s.statements) {
    WriteOptStmt(st.get());
  }
  WriteOptStmt(s.body.get());
  WriteOptStmt(s.otherwise.get());
  WriteOptStmt(s.init.get());
  WriteOptStmt(s.increment.get());
}

}  // namespace Agni::syntax_codec_internal
