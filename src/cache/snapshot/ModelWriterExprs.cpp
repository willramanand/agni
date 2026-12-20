#include "cache/snapshot/model_writer.h"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/binary.h"
#include "model/Ast.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteOptExpr(const Expr* e) {
  w.WriteBool(e != nullptr);
  if (e) {
    WriteExpr(*e);
  }
}

void AstWriter::WriteMatchValuePattern(const MatchValuePattern& vp) {
  WriteOptExpr(vp.low.get());
  WriteOptExpr(vp.high.get());
  w.WriteSpan(vp.span);
  w.WriteBool(vp.exclusive);
}

void AstWriter::WriteMatchPattern(const MatchPattern& mp) {
  w.WriteU8(static_cast<uint8_t>(mp.kind));
  w.WriteSpan(mp.span);
  w.WriteString(mp.name);
  WriteOptType(mp.struct_type);
  w.WriteVarUint(mp.entries.size());
  for (const auto& e : mp.entries) {
    w.WriteString(e.key);
    w.WriteSpan(e.span);
    w.WriteBool(e.sub != nullptr);
    if (e.sub) {
      WriteMatchPattern(*e.sub);
    }
  }
  w.WriteVarUint(mp.values.size());
  for (const auto& v : mp.values) {
    WriteMatchValuePattern(v);
  }
  w.WriteBool(mp.bool_val);
  w.WriteVarUint(mp.arity);
  w.WriteBool(mp.rest);
}

void AstWriter::WriteMatchArm(const MatchArm& arm) {
  w.WriteSpan(arm.span);
  w.WriteString(arm.variant);
  w.WriteVarUint(arm.fields.size());
  for (const auto& s : arm.fields) {
    w.WriteString(s);
  }
  w.WriteVarUint(arm.bindings.size());
  for (const auto& s : arm.bindings) {
    w.WriteString(s);
  }
  w.WriteVarUint(arm.field_indices.size());
  for (const size_t idx : arm.field_indices) {
    w.WriteVarUint(idx);
  }
  w.WriteVarUint(arm.symbols.size());
  for (const int sym : arm.symbols) {
    w.WriteVarInt(sym);
  }
  w.WriteVarUint(arm.types.size());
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
  w.WriteVarUint(arm.values.size());
  for (const auto& vp : arm.values) {
    WriteMatchValuePattern(vp);
  }
  w.WriteBool(arm.pattern != nullptr);
  if (arm.pattern) {
    WriteMatchPattern(*arm.pattern);
  }
  w.WriteVarUint(arm.payload_patterns.size());
  for (const auto& pp : arm.payload_patterns) {
    w.WriteBool(pp != nullptr);
    if (pp) {
      WriteMatchPattern(*pp);
    }
  }
  w.WriteVarUint(arm.or_group);
  w.WriteVarUint(arm.alternatives.size());
  for (const auto& alt : arm.alternatives) {
    w.WriteSpan(alt.span);
    w.WriteString(alt.variant);
    w.WriteVarUint(alt.fields.size());
    for (const auto& f : alt.fields) {
      w.WriteString(f);
    }
    w.WriteVarUint(alt.bindings.size());
    for (const auto& b : alt.bindings) {
      w.WriteString(b);
    }
    w.WriteVarUint(alt.payload_patterns.size());
    for (const auto& pp : alt.payload_patterns) {
      w.WriteBool(pp != nullptr);
      if (pp) {
        WriteMatchPattern(*pp);
      }
    }
    w.WriteBool(alt.positional);
  }
  w.WriteVarUint(arm.field_paths.size());
  for (const auto& fp : arm.field_paths) {
    w.WriteVarUint(fp.size());
    for (const size_t step : fp) {
      w.WriteVarUint(step);
    }
  }
  w.WriteVarUint(arm.field_tests.size());
  for (const auto& ft : arm.field_tests) {
    w.WriteVarUint(ft.path.size());
    for (const size_t step : ft.path) {
      w.WriteVarUint(step);
    }
    w.WriteVarUint(ft.ranges.size());
    for (const auto& r : ft.ranges) {
      w.WriteWide(r.low);
      w.WriteWide(r.high);
    }
    WriteType(ft.type);
    w.WriteBool(ft.is_bool);
    w.WriteBool(ft.bool_val);
    w.WriteSpan(ft.span);
    w.WriteBool(ft.is_tag);
    w.WriteVarUint(ft.tag);
  }
  w.WriteVarUint(arm.drop_paths.size());
  for (const auto& [dp, dt] : arm.drop_paths) {
    w.WriteVarUint(dp.size());
    for (const size_t step : dp) {
      w.WriteVarUint(step);
    }
    WriteType(dt);
  }
  WriteOptExpr(arm.guard.get());
  WriteOptExpr(arm.expr.get());
  WriteOptStmt(arm.body.get());
  WriteTargetPreds(arm.target_conditions);
}

void AstWriter::WriteExpr(const Expr& e) {
  w.WriteU8(static_cast<uint8_t>(e.kind));
  w.WriteU8(static_cast<uint8_t>(e.literal));
  w.WriteSpan(e.span);
  w.WriteString(e.text);
  uint32_t flags = 0;
  if (e.parenthesized) {
    flags |= (1u << 0);
  }
  if (e.raw_value_read) {
    flags |= (1u << 1);
  }
  if (e.range_index) {
    flags |= (1u << 2);
  }
  if (e.rest_defaults) {
    flags |= (1u << 3);
  }
  if (e.type_args_on_type) {
    flags |= (1u << 4);
  }
  if (e.self_spelled) {
    flags |= (1u << 5);
  }
  if (e.params_pack) {
    flags |= (1u << 6);
  }
  if (e.borrow_carried) {
    flags |= (1u << 7);
  }
  if (e.is_place) {
    flags |= (1u << 8);
  }
  if (e.mutable_place) {
    flags |= (1u << 9);
  }
  if (e.redundant_cast) {
    flags |= (1u << 11);
  }
  if (e.union_member) {
    flags |= (1u << 12);
  }
  if (e.terminates) {
    flags |= (1u << 13);
  }
  if (e.statement_match) {
    flags |= (1u << 14);
  }
  if (e.operands_first) {
    flags |= (1u << 15);
  }
  if (e.fresh_loan) {
    flags |= (1u << 16);
  }
  if (e.carried_view) {
    flags |= (1u << 17);
  }
  if (e.store_result) {
    flags |= (1u << 18);
  }
  if (e.scoped_spawn) {
    flags |= (1u << 19);
  }
  if (e.interpolation) {
    flags |= (1u << 20);
  }
  if (e.prechecked) {
    flags |= (1u << 21);
  }
  if (e.result_constructor) {
    flags |= (1u << 22);
  }
  if (e.layout_query) {
    flags |= (1u << 23);
  }
  if (e.embed_pending) {
    flags |= (1u << 24);
  }
  if (e.moves_opaque_inputs) {
    flags |= (1u << 25);
  }
  if (e.autoref) {
    flags |= (1u << 26);
  }
  // Optional-section presence bits in top bits / second mask to keep common
  // Exprs tiny:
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
  if (e.instance_call) {
    ext |= (1u << 9);
  }
  if (e.bound_interface || e.dyn_interface || e.dyn_slot_calls ||
      e.bound_arguments) {
    ext |= (1u << 10);
  }
  if (e.borrow_source || !e.borrow_field.empty() || e.borrow_sources_more ||
      e.store_into) {
    ext |= (1u << 11);
  }
  if (e.packed_align != 0 || e.bit_width != 0 || e.tree_depth != 1 ||
      e.module_segments != 0) {
    ext |= (1u << 12);
  }
  if (!e.field_names.empty() || !e.field_indices.empty()) {
    ext |= (1u << 13);
  }
  w.WriteVarUint(flags);
  w.WriteU16(ext);
  WriteType(e.type);
  if (ext & (1u << 0)) {
    w.WriteVarUint(e.args.size());
    for (const auto& a : e.args) {
      WriteOptExpr(a.get());
    }
  }
  if (ext & (1u << 1)) {
    w.WriteVarUint(e.arms.size());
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
    w.WriteWide(*e.constant);
  }
  if (ext & (1u << 5)) {
    w.WriteF64(*e.floating_constant);
  }
  if (ext & (1u << 6)) {
    w.LocalSym(e.symbol);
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
    WriteInstanceCall(*e.instance_call);
  }
  if (ext & (1u << 10)) {
    WriteIfaceRef(e.bound_interface);
    WriteIfaceRef(e.dyn_interface);
    w.WriteBool(e.dyn_slot_calls != nullptr);
    if (e.dyn_slot_calls) {
      w.WriteVarUint(e.dyn_slot_calls->size());
      for (const auto& sc : *e.dyn_slot_calls) {
        w.WriteBool(sc != nullptr);
        if (sc) {
          WriteInstanceCall(*sc);
        }
      }
    }
    w.WriteBool(e.bound_arguments != nullptr);
    if (e.bound_arguments) {
      w.WriteVarUint(e.bound_arguments->size());
      for (const auto& ba : *e.bound_arguments) {
        WriteType(ba);
      }
    }
  }
  if (ext & (1u << 11)) {
    w.WriteBool(e.borrow_source.has_value());
    if (e.borrow_source) {
      w.WriteVarUint(*e.borrow_source);
    }
    w.WriteVarUint(e.borrow_field.size());
    for (const size_t bf : e.borrow_field) {
      w.WriteVarUint(bf);
    }
    w.WriteBool(e.borrow_sources_more != nullptr);
    if (e.borrow_sources_more) {
      w.WriteVarUint(e.borrow_sources_more->size());
      for (const size_t bs : *e.borrow_sources_more) {
        w.WriteVarUint(bs);
      }
    }
    WriteStorePlan(e.store_into);
  }
  if (ext & (1u << 12)) {
    w.WriteVarUint(e.packed_align);
    w.WriteVarUint(e.bit_width);
    w.WriteVarUint(e.tree_depth);
    w.WriteVarUint(e.module_segments);
  }
  if (ext & (1u << 13)) {
    w.WriteVarUint(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.WriteString(fn);
    }
    w.WriteVarUint(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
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
  w.WriteU16(flags);
  w.WriteSpan(s.span);
  w.LocalSym(s.symbol);
  w.WriteVarInt(s.loop_depth);
  w.WriteString(s.name);
  if (flags & (1u << 13)) {
    w.WriteString(s.op);
    w.WriteString(s.label);
  }
  if (s.destructure) {
    const auto& d = *s.destructure;
    WriteType(d.type);
    w.WriteVarUint(d.fields.size());
    for (const auto& x : d.fields) {
      w.WriteString(x);
    }
    w.WriteVarUint(d.names.size());
    for (const auto& x : d.names) {
      w.WriteString(x);
    }
    w.WriteVarUint(d.spans.size());
    for (const auto& x : d.spans) {
      w.WriteSpan(x);
    }
    w.WriteVarUint(d.indices.size());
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
    w.WriteVarUint(cf.prefix_types.size());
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
  w.WriteVarUint(s.statements.size());
  for (const auto& st : s.statements) {
    WriteOptStmt(st.get());
  }
  WriteOptStmt(s.body.get());
  WriteOptStmt(s.otherwise.get());
  WriteOptStmt(s.init.get());
  WriteOptStmt(s.increment.get());
}

}  // namespace Agni::snapshot_internal
