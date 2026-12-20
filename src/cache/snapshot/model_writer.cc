#include "cache/snapshot/model_writer.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/pointer_lookup.h"
#include "language/capabilities.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/unit.h"

namespace crux::snapshot_internal {

void AstWriter::Touch(const std::string& mod) {
  if (touched_modules && !mod.empty()) {
    touched_modules->insert(mod);
  }
}

void AstWriter::WriteUnitRef(const Unit* u) {
  if (!u) {
    w.WriteString("");
    return;
  }
  const auto it = ptrs.unit_to_mod.find(u);
  if (it == ptrs.unit_to_mod.end()) {
    ok = false;
    w.WriteString("");
    return;
  }
  Touch(it->second);
  w.WriteString(it->second);
}

void AstWriter::WriteModRef(const Module* m) {
  if (!m) {
    w.WriteString("");
    return;
  }
  const auto it = ptrs.mod_to_name.find(m);
  if (it == ptrs.mod_to_name.end()) {
    ok = false;
    w.WriteString("");
    return;
  }
  Touch(it->second);
  w.WriteString(it->second);
}

void AstWriter::WriteIfaceRef(const Interface* iface) {
  if (!iface) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.iface_to_ref.find(iface);
  if (it == ptrs.iface_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.iface_idx);
}

void AstWriter::WriteFnRef(const Function* fn) {
  if (!fn) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.fn_to_ref.find(fn);
  if (it == ptrs.fn_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(it->second.kind);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.fn_idx);
}

void AstWriter::WriteStructRef(const Structure* st) {
  if (!st) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.struct_to_ref.find(st);
  if (it == ptrs.struct_to_ref.end()) {
    if (const auto env = ptrs.closure_env_to_mod.find(st);
        env != ptrs.closure_env_to_mod.end()) {
      Touch(env->second);
      w.WriteU8(2);
      w.WriteString(env->second);
      w.WriteString(st->type.name.str());
      return;
    }
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.struct_idx);
}

void AstWriter::WriteEnumRef(const Enumeration* en) {
  if (!en) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.enum_to_ref.find(en);
  if (it == ptrs.enum_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.enum_idx);
}

void AstWriter::WriteConstRef(const Constant* c) {
  if (!c) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.const_to_ref.find(c);
  if (it == ptrs.const_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.const_idx);
}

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
  if (!t.length_text.empty()) {
    flags |= (1u << 6);
  }
  if (!t.spelling.empty()) {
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
  if (!t.parameter_scope.empty()) {
    flags |= (1u << 14);
  }
  w.WriteU16(flags);
  w.WriteString(t.name.str());
  if (!t.parameter_scope.empty()) {
    w.WriteString(t.parameter_scope);
  }
  if (t.length != 0) {
    w.WriteVarUint(t.length);
  }
  if (!t.length_text.empty()) {
    w.WriteString(t.length_text);
  }
  if (!t.spelling.empty()) {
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
  if (!e.link_name.empty()) {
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
  if (!s.op.empty() || !s.label.empty()) {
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

void AstWriter::WriteReceiverView(const ReceiverView& rv) {
  w.WriteBool(rv.active);
  w.WriteVarUint(rv.entries.size());
  for (const auto& e : rv.entries) {
    w.WriteVarUint(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.WriteString(fn);
    }
    w.WriteVarUint(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
      w.WriteVarUint(fi);
    }
    w.WriteBool(e.exclusive);
    w.WriteSpan(e.span);
  }
}

void AstWriter::WriteFunction(const Function& f, bool as_poll) {
  // G5.0: an `async fn` carries its operation type (by name: it lives in
  // `closure_environments`) and its poll inline; any other async wiring is
  // unencodable.
  const bool wired =
      f.async_function && f.async_op && f.async_poll && !f.async_body;
  if (as_poll
          ? (!f.async_body || f.async_function || f.async_op || f.async_poll)
          : (f.async_function ? !wired
                              : (f.async_op || f.async_poll || f.async_body))) {
    ok = false;
    return;
  }
  w.WriteString(f.name);
  w.WriteString(f.link_name);
  WriteBuiltinAnns(f.annotations);
  WriteUserAnns(f.user_annotations);
  w.WriteString(f.inline_hint);
  w.WriteString(f.destructor_target);
  w.WriteString(f.borrow_from);
  w.WriteVarUint(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.WriteVarUint(x);
  }
  w.WriteU8(static_cast<uint8_t>(f.abi));
  w.WriteVarInt(f.dyn_slot);
  w.WriteBool(f.borrow_source.has_value());
  if (f.borrow_source) {
    w.WriteVarUint(*f.borrow_source);
  }
  w.WriteVarUint(f.borrow_from_more.size());
  for (const auto& s : f.borrow_from_more) {
    w.WriteString(s);
  }
  w.WriteBool(f.borrow_sources_more != nullptr);
  if (f.borrow_sources_more) {
    w.WriteVarUint(f.borrow_sources_more->size());
    for (const size_t x : *f.borrow_sources_more) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.receiver_view_span);
  w.WriteVarUint(f.receiver_view_entries.size());
  for (const auto& s : f.receiver_view_entries) {
    w.WriteString(s);
  }
  WriteReceiverView(f.exported_receiver_view);
  WriteReceiverView(f.inferred_receiver_view);
  w.WriteSpan(f.span);
  uint64_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint64_t{1} << bit);
    }
  };
  set_bit(0, f.borrow_carried);
  set_bit(1, f.c_variadic);
  set_bit(2, f.public_symbol);
  set_bit(3, f.receiver);
  set_bit(4, f.linear_consumer);
  set_bit(5, f.fresh_loan);
  set_bit(6, f.carried_view);
  set_bit(7, f.foreign_symbol);
  set_bit(8, f.foreign_table);
  // Bit 9 retired. Reflection roles are rebound from source annotations.
  set_bit(10, f.store_result);
  set_bit(11, f.scoped_spawn);
  set_bit(12, f.scope_entry);
  set_bit(13, f.scope_body);
  set_bit(14, f.unsafe_function);
  set_bit(15, f.const_fn);
  set_bit(16, f.const_ready);
  set_bit(17, f.package_only);
  set_bit(18, f.never_result);
  set_bit(19, f.instance);
  set_bit(20, f.body_portable);
  set_bit(21, f.summary_skipped);
  set_bit(22, f.poisoned);
  set_bit(23, f.sealed_builtin);
  set_bit(24, f.builtin);
  set_bit(25, f.default_body_template);
  set_bit(26, f.default_needs_record);
  set_bit(27, f.default_needs_enum);
  set_bit(28, f.has_default_body);
  set_bit(29, f.placeholder);
  set_bit(30, f.partial_body);
  set_bit(31, f.expression_body);
  set_bit(32, f.closure);
  set_bit(33, f.closure_scanned);
  set_bit(34, f.closure_rewritten);
  set_bit(35, f.receiver_view_written);
  set_bit(36, f.test);
  set_bit(37, f.test_serial);
  set_bit(38, f.bench);
  set_bit(39, f.panic_hook);
  set_bit(40, f.async_function);
  set_bit(42, f.infer_closure_result);
  w.WriteVarUint(flags);
  w.WriteU8(static_cast<uint8_t>(f.c_abi));
  WriteStorePlan(f.store_into);
  w.WriteVarUint(f.target_features.size());
  for (const auto& s : f.target_features) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.inherited_target_features.size());
  for (const auto& s : f.inherited_target_features) {
    w.WriteString(s);
  }
  WriteGenericParams(f.generics);
  WriteGenericParams(f.owner_bounds);
  w.WriteSpan(f.owner_bounds_span);
  w.WriteVarUint(f.owner_generics);
  WriteOptType(f.method_type);
  w.WriteBool(f.conformance_statement.has_value());
  if (f.conformance_statement) {
    w.WriteVarUint(*f.conformance_statement);
  }
  w.WriteVarUint(f.also_implements.size());
  for (const size_t x : f.also_implements) {
    w.WriteVarUint(x);
  }
  WriteOptType(f.receiver_path);
  WriteOptType(f.conformance_qualifier);
  WriteIfaceRef(f.bound_interface);
  WriteIfaceRef(f.dyn_interface);
  WriteFnRef(f.default_template);
  w.WriteBool(f.bound_arguments != nullptr);
  if (f.bound_arguments) {
    w.WriteVarUint(f.bound_arguments->size());
    for (const auto& t : *f.bound_arguments) {
      WriteType(t);
    }
  }
  WriteType(f.result);
  w.WriteVarUint(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.WriteString(p.name);
    WriteType(p.type);
    w.WriteSpan(p.span);
    w.WriteBool(p.mutable_binding);
    w.LocalSym(p.symbol);
    w.WriteBool(p.raw_address);
    w.WriteBool(p.params);
    w.WriteBool(p.pinning);
  }
  w.WriteVarUint(f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    w.WriteBool(bit);
  }
  w.WriteVarUint(f.replacement_spans.size());
  for (const auto& sp : f.replacement_spans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(f.replacement_calls.size());
  for (const auto& rc : f.replacement_calls) {
    w.WriteString(rc.callee);
    w.WriteVarUint(rc.callee_parameter);
    w.WriteVarUint(rc.parameter);
    w.WriteSpan(rc.span);
  }
  WriteOptStmt(f.body.get());
  w.WriteSpan(f.lazy_body);
  WriteTargetPreds(f.target_conditions);
  w.WriteVarUint(f.closure_outer.size());
  for (const auto& s : f.closure_outer) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.closure_moves.size());
  for (const auto& s : f.closure_moves) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.closure_captures.size());
  for (const auto& cap : f.closure_captures) {
    w.WriteString(cap.name);
    uint8_t cflags = 0;
    if (cap.assigned) {
      cflags |= (1u << 0);
    }
    if (cap.receiver) {
      cflags |= (1u << 1);
    }
    if (cap.called) {
      cflags |= (1u << 2);
    }
    if (cap.by_copy) {
      cflags |= (1u << 3);
    }
    if (cap.written_through) {
      cflags |= (1u << 4);
    }
    if (cap.moved) {
      cflags |= (1u << 5);
    }
    if (cap.consumed) {
      cflags |= (1u << 6);
    }
    w.WriteU8(cflags);
    w.WriteU8(cap.reborrow);
    w.WriteVarUint(cap.methods.size());
    for (const auto& m : cap.methods) {
      w.WriteString(m);
    }
    w.WriteVarUint(cap.passed.size());
    for (const auto& [cn, ci] : cap.passed) {
      w.WriteString(cn);
      w.WriteVarUint(ci);
    }
  }
  w.WriteVarUint(f.partial_moves.size());
  for (const auto& [sym, path] : f.partial_moves) {
    w.WriteVarInt(sym);
    w.WriteVarUint(path.size());
    for (const size_t x : path) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.doc);
  w.WriteString(f.test_name);
  w.WriteString(f.test_panics);
  w.WriteVarUint(f.test_tags.size());
  for (const auto& s : f.test_tags) {
    w.WriteString(s);
  }
  if (f.async_function && !as_poll) {
    // G5.0: the operation type (laid out by the async transform) and its poll.
    WriteStructRef(f.async_op);
    WriteFunction(*f.async_poll, true);
  }
}

void AstWriter::WriteField(const Field& f) {
  w.WriteString(f.name);
  WriteType(f.type);
  w.WriteSpan(f.span);
  w.WriteBool(f.public_symbol);
  w.WriteBool(f.package_only);
  w.WriteSpan(f.doc);
  WriteBuiltinAnns(f.annotations);
  WriteUserAnns(f.user_annotations);
  w.WriteBool(f.has_default);
}

void AstWriter::WriteStructure(const Structure& s, bool is_program_owned) {
  if (!s.async_fn && (!s.async_slots.empty() || s.async_states != 0)) {
    ok = false;  // a frame layout without its async fn: not an operation type
    return;
  }
  WriteFnRef(s.destructor);
  // `Structure::interface_methods` is persisted in
  // `ProgramTablesBlob::struct_interface_methods` so cross-module stdlib impls
  // (`std.path` -> `StringView impl PathLike`, etc.) survive subset-filtered
  // union-merges.
  if (s.tuple) {
    auto* saved_touched = touched_modules;
    touched_modules =
        nullptr;  // tuple's `generic_unit` is an arbitrary first-creator unit
    if (s.generic_unit && ptrs.unit_to_mod.contains(s.generic_unit)) {
      WriteUnitRef(s.generic_unit);
    } else {
      // Pure-stdlib tuple first created by `units[0]`: serialize empty and let
      // `read_structure` assign `fallback_std_unit`.
      w.WriteString("");
    }
    touched_modules = saved_touched;
  } else {
    WriteUnitRef(s.generic_unit);
  }
  if (is_program_owned) {
    WriteStructRef(s.instance_of);
  }
  w.WriteVarUint(s.instance_depth);
  WriteFnRef(s.closure);
  // G5.0: an async fn's operation type: its fn and the frame the async
  // transform laid out (slot value / flag = field indices; flag 0 = none, else
  // index + 1).
  WriteFnRef(s.async_fn);
  w.WriteVarUint(s.async_states);
  w.WriteVarUint(s.async_slots.size());
  for (const auto& slot : s.async_slots) {
    w.LocalSym(slot.symbol);
    w.WriteVarUint(slot.value);
    w.WriteVarUint(slot.flag == SIZE_MAX ? 0 : uint64_t{slot.flag} + 1);
  }
  w.WriteSpan(s.span);
  w.WriteSpan(s.doc);
  w.WriteVarUint(s.fields.size());
  for (const auto& fld : s.fields) {
    WriteField(fld);
  }
  WriteGenericParams(s.generics);
  w.WriteVarUint(s.written_fields.size());
  for (const auto& wf : s.written_fields) {
    WriteType(wf);
  }
  w.WriteVarUint(s.instance_args.size());
  for (const auto& ia : s.instance_args) {
    WriteType(ia);
  }
  WriteTargetPreds(s.target_conditions);
  WriteBuiltinAnns(s.annotations);
  WriteUserAnns(s.user_annotations);
  w.WriteU8(s.meta_annotation_targets);
  w.WriteVarUint(s.c_enum_members.size());
  for (const auto& m : s.c_enum_members) {
    w.WriteString(m.name);
    w.WriteString(m.value);
    w.WriteSpan(m.span);
  }
  w.WriteVarUint(s.linear_consumers.size());
  for (const auto& lc : s.linear_consumers) {
    w.WriteString(lc);
  }
  w.WriteString(s.name);
  w.WriteString(s.module_name);
  WriteType(s.type);
  uint32_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, s.public_symbol);
  set_bit(1, s.poisoned);
  set_bit(2, s.placeholder);
  set_bit(3, s.c_layout);
  set_bit(4, s.reflect);
  set_bit(5, s.c_union);
  set_bit(6, s.ref_struct);
  set_bit(7, s.tuple);
  set_bit(8, s.linear);
  set_bit(9, s.closure_mutable);
  set_bit(10, s.closure_once);
  set_bit(11, s.distinct);
  set_bit(12, s.c_enum);
  set_bit(13, s.c_opaque);
  set_bit(14, s.unsafe_share);
  set_bit(15, s.unsafe_transfer);
  set_bit(16, s.unsafe_reload_safe);
  set_bit(17, s.not_share);
  set_bit(18, s.not_transfer);
  set_bit(19, s.not_reload_safe);
  set_bit(20, s.not_copy);
  set_bit(21, s.promised_copy);
  set_bit(22, s.promised_plain);
  w.WriteVarUint(flags);
  w.WriteVarUint(s.share_needs.size());
  for (const uint8_t x : s.share_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.transfer_needs.size());
  for (const uint8_t x : s.transfer_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.reload_safe_needs.size());
  for (const uint8_t x : s.reload_safe_needs) {
    w.WriteU8(x);
  }
  if (s.not_share) {
    w.WriteSpan(s.not_share_span);
  }
  if (s.not_transfer) {
    w.WriteSpan(s.not_transfer_span);
  }
  if (s.not_reload_safe) {
    w.WriteSpan(s.not_reload_safe_span);
  }
  if (s.not_copy) {
    w.WriteSpan(s.not_copy_span);
  }
  if (s.promised_copy) {
    w.WriteSpan(s.promised_copy_span);
    w.WriteVarUint(s.copy_needs.size());
    for (const uint8_t x : s.copy_needs) {
      w.WriteU8(x);
    }
  }
  if (s.promised_plain) {
    w.WriteSpan(s.promised_plain_span);
    w.WriteVarUint(s.plain_needs.size());
    for (const uint8_t x : s.plain_needs) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(s.cap_formulas);
}

void AstWriter::WriteCapFormulas(const CapFormulas& f) {
  const bool valid = f.valid && f.graph != nullptr;
  w.WriteBool(valid);
  if (!valid) {
    return;
  }
  const auto& src = f.graph->nodes;
  std::unordered_map<uint32_t, uint32_t> remap;
  std::vector<CapFormulaNode> local;
  local.push_back({CapFormulaNode::ConstFalse, 0, 0, 0, 0});
  local.push_back({CapFormulaNode::ConstTrue, 0, 0, 0, 0});
  remap.emplace(CapFormulaGraph::kFalse, 0);
  remap.emplace(CapFormulaGraph::kTrue, 1);
  struct Frame {
    uint32_t id;
    bool post;
  };
  std::vector<Frame> stack;
  for (const uint32_t root : f.props) {
    if (root < 2 || root >= src.size() || remap.contains(root)) {
      continue;
    }
    stack.push_back({root, false});
    while (!stack.empty()) {
      const auto [id, post] = stack.back();
      stack.pop_back();
      if (id < 2 || id >= src.size() || remap.contains(id)) {
        continue;
      }
      CapFormulaNode node = src[id];
      if (!post &&
          (node.op == CapFormulaNode::And || node.op == CapFormulaNode::Or)) {
        stack.push_back({id, true});
        if (node.rhs >= 2 && !remap.contains(node.rhs)) {
          stack.push_back({node.rhs, false});
        }
        if (node.lhs >= 2 && !remap.contains(node.lhs)) {
          stack.push_back({node.lhs, false});
        }
        continue;
      }
      if (node.op == CapFormulaNode::And || node.op == CapFormulaNode::Or) {
        node.lhs = remap[node.lhs];
        node.rhs = remap[node.rhs];
      }
      const uint32_t local_id = static_cast<uint32_t>(local.size());
      remap.emplace(id, local_id);
      local.push_back(node);
    }
  }
  w.WriteVarUint(local.size());
  for (size_t i = 2; i < local.size(); ++i) {
    const auto& n = local[i];
    w.WriteU8(static_cast<uint8_t>(n.op));
    w.WriteU8(n.prop);
    w.WriteVarUint(n.param_index);
    w.WriteVarUint(n.lhs);
    w.WriteVarUint(n.rhs);
  }
  for (const uint32_t root : f.props) {
    const auto it = remap.find(root);
    w.WriteVarUint(it != remap.end() ? it->second : 0);
  }
}

void AstWriter::WriteEnumeration(const Enumeration& e, bool is_program_owned,
                                 const std::string* override_module_name) {
  w.WriteString(e.name);
  w.WriteString(override_module_name ? *override_module_name : e.module_name);
  WriteType(e.type);
  w.WriteSpan(e.span);
  w.WriteBool(e.public_symbol);
  WriteOptType(e.repr_type);
  w.WriteSpan(e.repr_span);
  w.WriteVarUint(e.variants.size());
  for (const auto& v : e.variants) {
    w.WriteString(v.name);
    w.WriteSpan(v.span);
    w.WriteVarUint(v.fields.size());
    for (const auto& f : v.fields) {
      WriteField(f);
    }
    w.WriteSpan(v.doc);
    w.WriteBool(v.wraps);
    WriteTargetPreds(v.target_conditions);
    w.WriteBool(v.inactive);
    WriteUserAnns(v.user_annotations);
    WriteOptExpr(v.discriminant.get());
    w.WriteBool(v.has_discriminant);
    w.WriteWide(v.discriminant_value);
  }
  WriteBuiltinAnns(e.annotations);
  WriteUserAnns(e.user_annotations);
  WriteGenericParams(e.generics);
  WriteUnitRef(e.generic_unit);
  w.WriteVarUint(e.written_fields.size());
  for (const auto& wf : e.written_fields) {
    w.WriteVarUint(wf.size());
    for (const auto& t : wf) {
      WriteType(t);
    }
  }
  if (is_program_owned) {
    WriteEnumRef(e.instance_of);
  }
  w.WriteVarUint(e.instance_args.size());
  for (const auto& ia : e.instance_args) {
    WriteType(ia);
  }
  w.WriteVarUint(e.instance_depth);
  WriteFnRef(e.destructor);
  WriteTargetPreds(e.target_conditions);
  uint16_t flags = 0;
  if (e.ref_enum) {
    flags |= (1u << 0);
  }
  if (e.linear) {
    flags |= (1u << 1);
  }
  if (e.poisoned) {
    flags |= (1u << 2);
  }
  if (e.placeholder) {
    flags |= (1u << 3);
  }
  if (e.unsafe_share) {
    flags |= (1u << 4);
  }
  if (e.unsafe_transfer) {
    flags |= (1u << 5);
  }
  if (e.unsafe_reload_safe) {
    flags |= (1u << 6);
  }
  if (e.not_share) {
    flags |= (1u << 7);
  }
  if (e.not_transfer) {
    flags |= (1u << 8);
  }
  if (e.not_reload_safe) {
    flags |= (1u << 9);
  }
  if (e.not_copy) {
    flags |= (1u << 10);
  }
  if (e.promised_copy) {
    flags |= (1u << 11);
  }
  if (e.promised_plain) {
    flags |= (1u << 12);
  }
  w.WriteU16(flags);
  w.WriteVarInt(e.import_phase);
  w.WriteSpan(e.doc);
  w.WriteVarUint(e.share_needs.size());
  for (const uint8_t x : e.share_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.transfer_needs.size());
  for (const uint8_t x : e.transfer_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.reload_safe_needs.size());
  for (const uint8_t x : e.reload_safe_needs) {
    w.WriteU8(x);
  }
  if (e.not_share) {
    w.WriteSpan(e.not_share_span);
  }
  if (e.not_transfer) {
    w.WriteSpan(e.not_transfer_span);
  }
  if (e.not_reload_safe) {
    w.WriteSpan(e.not_reload_safe_span);
  }
  if (e.not_copy) {
    w.WriteSpan(e.not_copy_span);
  }
  if (e.promised_copy) {
    w.WriteSpan(e.promised_copy_span);
    w.WriteVarUint(e.copy_needs.size());
    for (const uint8_t x : e.copy_needs) {
      w.WriteU8(x);
    }
  }
  if (e.promised_plain) {
    w.WriteSpan(e.promised_plain_span);
    w.WriteVarUint(e.plain_needs.size());
    for (const uint8_t x : e.plain_needs) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(e.cap_formulas);
}

void AstWriter::WriteAssocType(const AssociatedType& a) {
  w.WriteString(a.name);
  WriteOptType(a.type);
  w.WriteSpan(a.span);
  WriteOptType(a.resolved);
  w.WriteBool(a.ref);
  w.WriteSpan(a.doc);
  w.WriteVarUint(a.head);
  WriteGenericParams(a.bound);
  w.WriteBool(a.bound_resolved);
}

void AstWriter::WriteAssocConst(const AssociatedConst& c) {
  w.WriteString(c.name);
  WriteType(c.type);
  w.WriteSpan(c.span);
  w.WriteSpan(c.doc);
  w.WriteVarUint(c.head);
  WriteOptType(c.resolved);
}

void AstWriter::WriteUnitBlob(const Unit& u, bool allow_bypassed_hops) {
  const auto& m = u.module;
  if (!m.embeds.empty() || (!allow_bypassed_hops && !u.embedded.empty()) ||
      !m.condition_blocks.empty()) {
    ok = false;
    return;
  }
  w.WriteString(m.name);
  w.WriteSpan(m.doc);
  w.WriteBool(m.inactive);
  WriteTargetPreds(m.target_conditions);
  w.WriteVarUint(m.condition_inputs.size());
  for (const auto& ci : m.condition_inputs) {
    w.WriteString(ci);
  }
  w.WriteVarUint(u.inactive_spans.size());
  for (const auto& sp : u.inactive_spans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(u.implicit_import_uses.size());
  for (const Module* im : u.implicit_import_uses) {
    WriteModRef(im);
  }

  // Imports
  w.WriteVarUint(m.imports.size());
  for (const auto& imp : m.imports) {
    w.WriteString(imp.path);
    w.WriteString(imp.alias);
    w.WriteSpan(imp.span);
    WriteTargetPreds(imp.target_conditions);
    w.WriteBool(imp.public_symbol);
  }

  // Visibility sets
  w.WriteVarUint(m.std_only.size());
  for (const auto& [k, sp] : m.std_only) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }
  w.WriteVarUint(m.pkg_only.size());
  for (const auto& [k, sp] : m.pkg_only) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }

  // Structures, Enumerations, Interfaces, Functions, Synthesized Methods
  w.WriteVarUint(m.structures.size());
  for (const auto& s : m.structures) {
    WriteStructure(s, false);
  }

  w.WriteVarUint(m.enumerations.size());
  for (const auto& e : m.enumerations) {
    WriteEnumeration(e, false);
  }

  w.WriteVarUint(m.interfaces.size());
  for (const auto& iface : m.interfaces) {
    w.WriteString(iface.name);
    w.WriteString(iface.module_name);
    w.WriteSpan(iface.span);
    w.WriteBool(iface.public_symbol);
    WriteGenericParams(iface.generics);
    w.WriteVarUint(iface.requirements.size());
    for (const auto& req : iface.requirements) {
      WriteFunction(req);
    }
    w.WriteVarUint(iface.types.size());
    for (const auto& at : iface.types) {
      WriteAssocType(at);
    }
    w.WriteVarUint(iface.constants.size());
    for (const auto& ac : iface.constants) {
      WriteAssocConst(ac);
    }
    WriteTargetPreds(iface.target_conditions);
    w.WriteBool(iface.poisoned);
    w.WriteBool(iface.placeholder);
    w.WriteBool(iface.unsafe_interface);
    w.WriteSpan(iface.doc);
    WriteBuiltinAnns(iface.annotations);
  }

  w.WriteVarUint(m.functions.size());
  for (const auto& f : m.functions) {
    WriteFunction(f);
  }

  w.WriteVarUint(m.synthesized_methods.size());
  for (const auto& fp : m.synthesized_methods) {
    w.WriteBool(fp != nullptr);
    if (fp) {
      WriteFunction(*fp);
    }
  }

  // Constants
  w.WriteVarUint(m.constants.size());
  for (const auto& c : m.constants) {
    w.WriteString(c.name);
    w.WriteString(c.link_name);
    WriteType(c.type);
    WriteOptExpr(c.expr.get());
    w.WriteSpan(c.span);
    w.WriteBool(c.public_symbol);
    w.WriteVarInt(c.symbol);
    WriteTargetPreds(c.target_conditions);
    w.WriteBool(c.poisoned);
    w.WriteBool(c.placeholder);
    w.WriteBool(c.late);
    w.WriteSpan(c.doc);
  }

  // Aliases
  w.WriteVarUint(m.aliases.size());
  for (const auto& al : m.aliases) {
    w.WriteString(al.name);
    WriteType(al.target);
    w.WriteSpan(al.span);
    w.WriteBool(al.public_symbol);
    WriteTargetPreds(al.target_conditions);
    WriteGenericParams(al.generics);
    WriteOptType(al.resolved);
    w.WriteBool(al.active);
    w.WriteVarUint(al.level);
    w.WriteVarUint(al.depth);
    w.WriteVarUint(al.result_positions);
    w.WriteBool(al.poisoned);
    w.WriteBool(al.placeholder);
    w.WriteSpan(al.doc);
  }

  // Globals
  w.WriteVarUint(m.globals.size());
  for (const auto& g : m.globals) {
    w.WriteString(g.name);
    w.WriteSpan(g.span);
    WriteOptType(g.annotation);
    WriteOptExpr(g.initializer.get());
    WriteType(g.type);
    w.WriteString(g.link_name);
    WriteTargetPreds(g.target_conditions);
    WriteBuiltinAnns(g.annotations);
    WriteUserAnns(g.user_annotations);
    w.WriteU8(g.meta_annotation_targets);
    w.WriteSpan(g.doc);
    uint16_t gflags = 0;
    if (g.mutable_binding) {
      gflags |= (1u << 0);
    }
    if (g.public_symbol) {
      gflags |= (1u << 1);
    }
    if (g.c_extern) {
      gflags |= (1u << 2);
    }
    if (g.dllimport) {
      gflags |= (1u << 3);
    }
    if (g.poisoned) {
      gflags |= (1u << 4);
    }
    if (g.is_static) {
      gflags |= (1u << 5);
    }
    if (g.writable) {
      gflags |= (1u << 6);
    }
    if (g.per_thread) {
      gflags |= (1u << 7);
    }
    w.WriteU16(gflags);
    w.WriteVarUint(g.size);
    w.WriteVarUint(g.align);
    w.WriteRawString(g.image);
  }

  // Statement records
  w.WriteVarUint(m.statement_records.size());
  for (const auto& sr : m.statement_records) {
    WriteType(sr.interface_type);
    WriteType(sr.target);
    w.WriteSpan(sr.span);
    w.WriteSpan(sr.interface_span);
    w.WriteSpan(sr.target_span);
    w.WriteVarUint(sr.types.size());
    for (const auto& at : sr.types) {
      WriteAssocType(at);
    }
    WriteTargetPreds(sr.target_conditions);
    WriteGenericParams(sr.statement_generics);
    WriteOptType(sr.resolved_target);
    w.WriteBool(sr.poisoned);
    w.WriteBool(sr.unsafe_marker);
  }

  // Conformances
  w.WriteVarUint(m.conformances.size());
  for (const auto& cd : m.conformances) {
    WriteType(cd.interface_type);
    WriteType(cd.target);
    w.WriteSpan(cd.span);
    w.WriteSpan(cd.interface_span);
    w.WriteSpan(cd.target_span);
    w.WriteBool(cd.unsafe_marker);
    w.WriteBool(cd.negated);
    w.WriteSpan(cd.statement_span);
    w.WriteBool(cd.statement);
    WriteTargetPreds(cd.target_conditions);
    WriteGenericParams(cd.statement_generics);
    w.WriteSpan(cd.doc);
    WriteOptType(cd.resolved_target);
    w.WriteBool(cd.statement_record.has_value());
    if (cd.statement_record) {
      w.WriteVarUint(*cd.statement_record);
    }
    w.WriteBool(cd.owner.has_value());
    if (cd.owner) {
      w.WriteVarUint(*cd.owner);
    }
    w.WriteBool(cd.owner_enumeration);
    w.WriteBool(cd.poisoned);
  }

  // Associated definitions
  w.WriteVarUint(m.associated_definitions.size());
  for (const auto& ad : m.associated_definitions) {
    WriteType(ad.owner);
    WriteOptType(ad.interface);
    w.WriteString(ad.name);
    WriteType(ad.type);
    w.WriteSpan(ad.span);
    WriteTargetPreds(ad.target_conditions);
    WriteOptType(ad.resolved);
    w.WriteBool(ad.statement);
    w.WriteBool(ad.poisoned);
  }

  // ExplicitOwnerArgs
  w.WriteVarUint(m.explicit_owner_args.size());
  for (const auto& eo : m.explicit_owner_args) {
    w.WriteString(eo.owner);
    w.WriteString(eo.suggestion);
    w.WriteSpan(eo.span);
    w.WriteVarUint(eo.respell.size());
    for (const auto& rs : eo.respell) {
      w.WriteString(rs);
    }
  }

  // Static assertions
  w.WriteVarUint(m.static_asserts.size());
  for (const auto& sa : m.static_asserts) {
    WriteOptExpr(sa.expr.get());
    w.WriteSpan(sa.span);
    WriteTargetPreds(sa.target_conditions);
  }
}

}  // namespace crux::snapshot_internal
