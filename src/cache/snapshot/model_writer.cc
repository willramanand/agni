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

void AstWriter::touch(const std::string& mod) {
  if (touched_modules && !mod.empty()) {
    touched_modules->insert(mod);
  }
}

void AstWriter::write_unit_ref(const Unit* u) {
  if (!u) {
    w.str("");
    return;
  }
  const auto it = ptrs.unit_to_mod.find(u);
  if (it == ptrs.unit_to_mod.end()) {
    ok = false;
    w.str("");
    return;
  }
  touch(it->second);
  w.str(it->second);
}

void AstWriter::write_mod_ref(const Module* m) {
  if (!m) {
    w.str("");
    return;
  }
  const auto it = ptrs.mod_to_name.find(m);
  if (it == ptrs.mod_to_name.end()) {
    ok = false;
    w.str("");
    return;
  }
  touch(it->second);
  w.str(it->second);
}

void AstWriter::write_iface_ref(const Interface* iface) {
  if (!iface) {
    w.u8(0);
    return;
  }
  const auto it = ptrs.iface_to_ref.find(iface);
  if (it == ptrs.iface_to_ref.end()) {
    ok = false;
    w.u8(0);
    return;
  }
  touch(it->second.module_name);
  w.u8(1);
  w.str(it->second.module_name);
  w.varu(it->second.iface_idx);
}

void AstWriter::write_fn_ref(const Function* fn) {
  if (!fn) {
    w.u8(0);
    return;
  }
  const auto it = ptrs.fn_to_ref.find(fn);
  if (it == ptrs.fn_to_ref.end()) {
    ok = false;
    w.u8(0);
    return;
  }
  touch(it->second.module_name);
  w.u8(it->second.kind);
  w.str(it->second.module_name);
  w.varu(it->second.fn_idx);
}

void AstWriter::write_struct_ref(const Structure* st) {
  if (!st) {
    w.u8(0);
    return;
  }
  const auto it = ptrs.struct_to_ref.find(st);
  if (it == ptrs.struct_to_ref.end()) {
    if (const auto env = ptrs.closure_env_to_mod.find(st);
        env != ptrs.closure_env_to_mod.end()) {
      touch(env->second);
      w.u8(2);
      w.str(env->second);
      w.str(st->type.name.str());
      return;
    }
    ok = false;
    w.u8(0);
    return;
  }
  touch(it->second.module_name);
  w.u8(1);
  w.str(it->second.module_name);
  w.varu(it->second.struct_idx);
}

void AstWriter::write_enum_ref(const Enumeration* en) {
  if (!en) {
    w.u8(0);
    return;
  }
  const auto it = ptrs.enum_to_ref.find(en);
  if (it == ptrs.enum_to_ref.end()) {
    ok = false;
    w.u8(0);
    return;
  }
  touch(it->second.module_name);
  w.u8(1);
  w.str(it->second.module_name);
  w.varu(it->second.enum_idx);
}

void AstWriter::write_const_ref(const Constant* c) {
  if (!c) {
    w.u8(0);
    return;
  }
  const auto it = ptrs.const_to_ref.find(c);
  if (it == ptrs.const_to_ref.end()) {
    ok = false;
    w.u8(0);
    return;
  }
  touch(it->second.module_name);
  w.u8(1);
  w.str(it->second.module_name);
  w.varu(it->second.const_idx);
}

void AstWriter::write_target_pred(const TargetPredicate& p) {
  w.u8(static_cast<uint8_t>(p.kind));
  w.str(p.predicate);
  w.str(p.value);
  w.span(p.span);
  w.varu(p.children.size());
  for (const auto& c : p.children) {
    write_target_pred(c);
  }
}

void AstWriter::write_target_preds(const std::vector<TargetPredicate>& v) {
  w.varu(v.size());
  for (const auto& p : v) {
    write_target_pred(p);
  }
}

void AstWriter::write_builtin_ann(const BuiltinAnnotation& a) {
  w.str(a.space);
  w.str(a.name);
  w.b(a.number.has_value());
  if (a.number) {
    w.varu(*a.number);
  }
  w.b(a.text.has_value());
  if (a.text) {
    w.str(*a.text);
  }
  w.span(a.span);
  w.varu(a.more_texts.size());
  for (const auto& mt : a.more_texts) {
    w.str(mt);
  }
  w.b(a.constant.has_value());
  if (a.constant) {
    w.str(*a.constant);
  }
  w.span(a.constant_span);
}

void AstWriter::write_builtin_anns(const std::vector<BuiltinAnnotation>& v) {
  w.varu(v.size());
  for (const auto& a : v) {
    write_builtin_ann(a);
  }
}

void AstWriter::write_user_ann(const UserAnnotation& u) {
  w.str(u.path);
  w.varu(u.segment_spans.size());
  for (const auto& s : u.segment_spans) {
    w.span(s);
  }
  w.span(u.path_span);
  w.span(u.span);
  write_opt_expr(u.init.get());
  w.str(u.resolved_struct);
  w.str(u.canonical_value);
  w.str(u.display_value);
  write_opt_expr(u.evaluated.get());
}

void AstWriter::write_user_anns(const std::vector<UserAnnotation>& v) {
  w.varu(v.size());
  for (const auto& u : v) {
    write_user_ann(u);
  }
}

void AstWriter::write_type_arg(const TypeArgument& a) {
  write_type(a.type);
  write_opt_expr(a.value.get());
  w.span(a.span);
  w.b(a.resolved);
}

void AstWriter::write_type_args(const TypeArguments& args) {
  w.varu(args.size());
  for (const auto& a : args) {
    write_type_arg(a);
  }
}

void AstWriter::write_type(const Type& t) {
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
  w.u16(flags);
  w.str(t.name.str());
  if (!t.parameter_scope.empty()) {
    w.str(t.parameter_scope);
  }
  if (t.length != 0) {
    w.varu(t.length);
  }
  if (!t.length_text.empty()) {
    w.str(t.length_text);
  }
  if (!t.spelling.empty()) {
    w.str(t.spelling);
  }
  if (t.length_expr) {
    write_expr(*t.length_expr);
  }
  if (t.element) {
    write_type(*t.element);
  }
  if (t.error) {
    write_type(*t.error);
  }
  if (t.traits) {
    w.varu(pack_traits(*t.traits));
  }
  if (t.args) {
    write_type_args(*t.args);
  }
  if (t.params) {
    w.varu(t.params->size());
    for (const auto& p : *t.params) {
      write_type(p);
    }
  }
}

void AstWriter::write_opt_type(const OptionalType& ot) {
  w.b(ot.has_value());
  if (ot) {
    write_type(*ot);
  }
}

void AstWriter::write_generic_param(const GenericParam& g) {
  w.str(g.name);
  w.span(g.span);
  w.varu(g.bounds.size());
  for (const auto& b : g.bounds) {
    w.str(b);
  }
  write_opt_type(g.const_type);
  write_opt_type(g.default_type);
  write_type(g.type);
  w.varu(g.interfaces.size());
  for (const auto& [u, iface] : g.interfaces) {
    (void)u;
    write_iface_ref(iface);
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
  w.u16(flags);
  if (g.requires_value) {
    write_unit_ref(g.requires_value->unit);
    w.span(g.requires_value->span);
    w.u8(g.requires_value->kind);
  }
  w.varu(g.bound_args.size());
  for (const auto& ba : g.bound_args) {
    w.b(ba != nullptr);
    if (ba) {
      write_type_args(*ba);
    }
  }
  w.varu(g.interface_args.size());
  for (const auto& ia : g.interface_args) {
    w.varu(ia.size());
    for (const auto& t : ia) {
      write_type(t);
    }
  }
  write_opt_type(g.fn_bound);
  write_opt_type(g.fn_signature);
  w.varu(g.result_members.size());
  for (const auto& member : g.result_members) {
    w.str(member.name);
    // A new ref tag keeps v10's ordinary edges unchanged. Older
    // readers reject unknown tags before decoding a target.
    if (member.wrapper) {
      w.u8(4);
    }
    write_fn_ref(member.target);
    if (member.target) {
      w.varu(member.parameter);
      if (member.wrapper) {
        write_type(*member.wrapper);
      }
    }
  }
  w.varu(g.projections.size());
  for (const auto& proj : g.projections) {
    write_generic_param(proj);
  }
}

void AstWriter::write_generic_params(const std::vector<GenericParam>& v) {
  w.varu(v.size());
  for (const auto& g : v) {
    write_generic_param(g);
  }
}

void AstWriter::write_store_plan(const StorePlan& sp) {
  w.b(sp != nullptr);
  if (!sp) {
    return;
  }
  w.varu(sp->size());
  for (const auto& si : *sp) {
    w.varu(si.dest);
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
    w.u8(flags);
    w.varu(si.sources.size());
    for (const auto& src : si.sources) {
      w.varu(src.index);
      w.u8(static_cast<uint8_t>(src.kind));
    }
  }
}

void AstWriter::write_instance_call(const InstanceCall& ic) {
  write_fn_ref(ic.generic);
  w.varu(ic.args.size());
  for (const auto& a : ic.args) {
    write_type(a);
  }
}

void AstWriter::write_opt_expr(const Expr* e) {
  w.b(e != nullptr);
  if (e) {
    write_expr(*e);
  }
}

void AstWriter::write_match_value_pattern(const MatchValuePattern& vp) {
  write_opt_expr(vp.low.get());
  write_opt_expr(vp.high.get());
  w.span(vp.span);
  w.b(vp.exclusive);
}

void AstWriter::write_match_pattern(const MatchPattern& mp) {
  w.u8(static_cast<uint8_t>(mp.kind));
  w.span(mp.span);
  w.str(mp.name);
  write_opt_type(mp.struct_type);
  w.varu(mp.entries.size());
  for (const auto& e : mp.entries) {
    w.str(e.key);
    w.span(e.span);
    w.b(e.sub != nullptr);
    if (e.sub) {
      write_match_pattern(*e.sub);
    }
  }
  w.varu(mp.values.size());
  for (const auto& v : mp.values) {
    write_match_value_pattern(v);
  }
  w.b(mp.bool_val);
  w.varu(mp.arity);
  w.b(mp.rest);
}

void AstWriter::write_match_arm(const MatchArm& arm) {
  w.span(arm.span);
  w.str(arm.variant);
  w.varu(arm.fields.size());
  for (const auto& s : arm.fields) {
    w.str(s);
  }
  w.varu(arm.bindings.size());
  for (const auto& s : arm.bindings) {
    w.str(s);
  }
  w.varu(arm.field_indices.size());
  for (const size_t idx : arm.field_indices) {
    w.varu(idx);
  }
  w.varu(arm.symbols.size());
  for (const int sym : arm.symbols) {
    w.vari(sym);
  }
  w.varu(arm.types.size());
  for (const auto& t : arm.types) {
    write_type(t);
  }
  w.varu(arm.variant_index);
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
  w.u8(flags);
  w.varu(arm.values.size());
  for (const auto& vp : arm.values) {
    write_match_value_pattern(vp);
  }
  w.b(arm.pattern != nullptr);
  if (arm.pattern) {
    write_match_pattern(*arm.pattern);
  }
  w.varu(arm.payload_patterns.size());
  for (const auto& pp : arm.payload_patterns) {
    w.b(pp != nullptr);
    if (pp) {
      write_match_pattern(*pp);
    }
  }
  w.varu(arm.or_group);
  w.varu(arm.alternatives.size());
  for (const auto& alt : arm.alternatives) {
    w.span(alt.span);
    w.str(alt.variant);
    w.varu(alt.fields.size());
    for (const auto& f : alt.fields) {
      w.str(f);
    }
    w.varu(alt.bindings.size());
    for (const auto& b : alt.bindings) {
      w.str(b);
    }
    w.varu(alt.payload_patterns.size());
    for (const auto& pp : alt.payload_patterns) {
      w.b(pp != nullptr);
      if (pp) {
        write_match_pattern(*pp);
      }
    }
    w.b(alt.positional);
  }
  w.varu(arm.field_paths.size());
  for (const auto& fp : arm.field_paths) {
    w.varu(fp.size());
    for (const size_t step : fp) {
      w.varu(step);
    }
  }
  w.varu(arm.field_tests.size());
  for (const auto& ft : arm.field_tests) {
    w.varu(ft.path.size());
    for (const size_t step : ft.path) {
      w.varu(step);
    }
    w.varu(ft.ranges.size());
    for (const auto& r : ft.ranges) {
      w.wide(r.low);
      w.wide(r.high);
    }
    write_type(ft.type);
    w.b(ft.is_bool);
    w.b(ft.bool_val);
    w.span(ft.span);
    w.b(ft.is_tag);
    w.varu(ft.tag);
  }
  w.varu(arm.drop_paths.size());
  for (const auto& [dp, dt] : arm.drop_paths) {
    w.varu(dp.size());
    for (const size_t step : dp) {
      w.varu(step);
    }
    write_type(dt);
  }
  write_opt_expr(arm.guard.get());
  write_opt_expr(arm.expr.get());
  write_opt_stmt(arm.body.get());
  write_target_preds(arm.target_conditions);
}

void AstWriter::write_expr(const Expr& e) {
  w.u8(static_cast<uint8_t>(e.kind));
  w.u8(static_cast<uint8_t>(e.literal));
  w.span(e.span);
  w.str(e.text);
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
  w.varu(flags);
  w.u16(ext);
  write_type(e.type);
  if (ext & (1u << 0)) {
    w.varu(e.args.size());
    for (const auto& a : e.args) {
      write_opt_expr(a.get());
    }
  }
  if (ext & (1u << 1)) {
    w.varu(e.arms.size());
    for (const auto& arm : e.arms) {
      w.b(arm != nullptr);
      if (arm) {
        write_match_arm(*arm);
      }
    }
  }
  if (ext & (1u << 2)) {
    write_expr(*e.count);
  }
  if (ext & (1u << 3)) {
    write_type(e.cast_type.get());
  }
  if (ext & (1u << 4)) {
    w.wide(*e.constant);
  }
  if (ext & (1u << 5)) {
    w.f64(*e.floating_constant);
  }
  if (ext & (1u << 6)) {
    w.local_sym(e.symbol);
    w.vari(e.dyn_slot);
    w.vari(e.wrap);
  }
  if (ext & (1u << 7)) {
    w.str(e.link_name);
  }
  if (ext & (1u << 8)) {
    write_type_args(*e.type_args);
  }
  if (ext & (1u << 9)) {
    write_instance_call(*e.instance_call);
  }
  if (ext & (1u << 10)) {
    write_iface_ref(e.bound_interface);
    write_iface_ref(e.dyn_interface);
    w.b(e.dyn_slot_calls != nullptr);
    if (e.dyn_slot_calls) {
      w.varu(e.dyn_slot_calls->size());
      for (const auto& sc : *e.dyn_slot_calls) {
        w.b(sc != nullptr);
        if (sc) {
          write_instance_call(*sc);
        }
      }
    }
    w.b(e.bound_arguments != nullptr);
    if (e.bound_arguments) {
      w.varu(e.bound_arguments->size());
      for (const auto& ba : *e.bound_arguments) {
        write_type(ba);
      }
    }
  }
  if (ext & (1u << 11)) {
    w.b(e.borrow_source.has_value());
    if (e.borrow_source) {
      w.varu(*e.borrow_source);
    }
    w.varu(e.borrow_field.size());
    for (const size_t bf : e.borrow_field) {
      w.varu(bf);
    }
    w.b(e.borrow_sources_more != nullptr);
    if (e.borrow_sources_more) {
      w.varu(e.borrow_sources_more->size());
      for (const size_t bs : *e.borrow_sources_more) {
        w.varu(bs);
      }
    }
    write_store_plan(e.store_into);
  }
  if (ext & (1u << 12)) {
    w.varu(e.packed_align);
    w.varu(e.bit_width);
    w.varu(e.tree_depth);
    w.varu(e.module_segments);
  }
  if (ext & (1u << 13)) {
    w.varu(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.str(fn);
    }
    w.varu(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
      w.varu(fi);
    }
  }
}

void AstWriter::write_opt_stmt(const Stmt* s) {
  w.b(s != nullptr);
  if (s) {
    write_stmt(*s);
  }
}

void AstWriter::write_stmt(const Stmt& s) {
  w.u8(static_cast<uint8_t>(s.kind));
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
  w.u16(flags);
  w.span(s.span);
  w.local_sym(s.symbol);
  w.vari(s.loop_depth);
  w.str(s.name);
  if (flags & (1u << 13)) {
    w.str(s.op);
    w.str(s.label);
  }
  if (s.destructure) {
    const auto& d = *s.destructure;
    write_type(d.type);
    w.varu(d.fields.size());
    for (const auto& x : d.fields) {
      w.str(x);
    }
    w.varu(d.names.size());
    for (const auto& x : d.names) {
      w.str(x);
    }
    w.varu(d.spans.size());
    for (const auto& x : d.spans) {
      w.span(x);
    }
    w.varu(d.indices.size());
    for (const size_t x : d.indices) {
      w.varu(x);
    }
    w.varu(d.arity);
    w.b(d.rest);
    w.b(d.tuple);
    w.b(d.allow_ref);
  }
  if (s.const_for) {
    const auto& cf = *s.const_for;
    w.u8(static_cast<uint8_t>(cf.kind));
    w.str(cf.var_name);
    w.span(cf.var_span);
    w.str(cf.param_name);
    write_generic_params(cf.bounds);
    w.varu(cf.prefix_types.size());
    for (const auto& pt : cf.prefix_types) {
      write_type(pt);
    }
    write_type(cf.target_type);
    write_type(cf.field_type);
    w.vari(cf.parent_variant_symbol);
  }
  if (s.annotation) {
    write_type(*s.annotation);
  }
  write_type(s.type);
  write_opt_expr(s.expr.get());
  write_opt_expr(s.condition.get());
  write_opt_expr(s.place.get());
  w.varu(s.statements.size());
  for (const auto& st : s.statements) {
    write_opt_stmt(st.get());
  }
  write_opt_stmt(s.body.get());
  write_opt_stmt(s.otherwise.get());
  write_opt_stmt(s.init.get());
  write_opt_stmt(s.increment.get());
}

void AstWriter::write_receiver_view(const ReceiverView& rv) {
  w.b(rv.active);
  w.varu(rv.entries.size());
  for (const auto& e : rv.entries) {
    w.varu(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.str(fn);
    }
    w.varu(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
      w.varu(fi);
    }
    w.b(e.exclusive);
    w.span(e.span);
  }
}

void AstWriter::write_function(const Function& f, bool as_poll) {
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
  w.str(f.name);
  w.str(f.link_name);
  write_builtin_anns(f.annotations);
  write_user_anns(f.user_annotations);
  w.str(f.inline_hint);
  w.str(f.destructor_target);
  w.str(f.borrow_from);
  w.varu(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.str(s);
  }
  w.varu(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.varu(x);
  }
  w.u8(static_cast<uint8_t>(f.abi));
  w.vari(f.dyn_slot);
  w.b(f.borrow_source.has_value());
  if (f.borrow_source) {
    w.varu(*f.borrow_source);
  }
  w.varu(f.borrow_from_more.size());
  for (const auto& s : f.borrow_from_more) {
    w.str(s);
  }
  w.b(f.borrow_sources_more != nullptr);
  if (f.borrow_sources_more) {
    w.varu(f.borrow_sources_more->size());
    for (const size_t x : *f.borrow_sources_more) {
      w.varu(x);
    }
  }
  w.span(f.receiver_view_span);
  w.varu(f.receiver_view_entries.size());
  for (const auto& s : f.receiver_view_entries) {
    w.str(s);
  }
  write_receiver_view(f.exported_receiver_view);
  write_receiver_view(f.inferred_receiver_view);
  w.span(f.span);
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
  w.varu(flags);
  w.u8(static_cast<uint8_t>(f.c_abi));
  write_store_plan(f.store_into);
  w.varu(f.target_features.size());
  for (const auto& s : f.target_features) {
    w.str(s);
  }
  w.varu(f.inherited_target_features.size());
  for (const auto& s : f.inherited_target_features) {
    w.str(s);
  }
  write_generic_params(f.generics);
  write_generic_params(f.owner_bounds);
  w.span(f.owner_bounds_span);
  w.varu(f.owner_generics);
  write_opt_type(f.method_type);
  w.b(f.conformance_statement.has_value());
  if (f.conformance_statement) {
    w.varu(*f.conformance_statement);
  }
  w.varu(f.also_implements.size());
  for (const size_t x : f.also_implements) {
    w.varu(x);
  }
  write_opt_type(f.receiver_path);
  write_opt_type(f.conformance_qualifier);
  write_iface_ref(f.bound_interface);
  write_iface_ref(f.dyn_interface);
  write_fn_ref(f.default_template);
  w.b(f.bound_arguments != nullptr);
  if (f.bound_arguments) {
    w.varu(f.bound_arguments->size());
    for (const auto& t : *f.bound_arguments) {
      write_type(t);
    }
  }
  write_type(f.result);
  w.varu(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.str(p.name);
    write_type(p.type);
    w.span(p.span);
    w.b(p.mutable_binding);
    w.local_sym(p.symbol);
    w.b(p.raw_address);
    w.b(p.params);
    w.b(p.pinning);
  }
  w.varu(f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    w.b(bit);
  }
  w.varu(f.replacement_spans.size());
  for (const auto& sp : f.replacement_spans) {
    w.span(sp);
  }
  w.varu(f.replacement_calls.size());
  for (const auto& rc : f.replacement_calls) {
    w.str(rc.callee);
    w.varu(rc.callee_parameter);
    w.varu(rc.parameter);
    w.span(rc.span);
  }
  write_opt_stmt(f.body.get());
  w.span(f.lazy_body);
  write_target_preds(f.target_conditions);
  w.varu(f.closure_outer.size());
  for (const auto& s : f.closure_outer) {
    w.str(s);
  }
  w.varu(f.closure_moves.size());
  for (const auto& s : f.closure_moves) {
    w.str(s);
  }
  w.varu(f.closure_captures.size());
  for (const auto& cap : f.closure_captures) {
    w.str(cap.name);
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
    w.u8(cflags);
    w.u8(cap.reborrow);
    w.varu(cap.methods.size());
    for (const auto& m : cap.methods) {
      w.str(m);
    }
    w.varu(cap.passed.size());
    for (const auto& [cn, ci] : cap.passed) {
      w.str(cn);
      w.varu(ci);
    }
  }
  w.varu(f.partial_moves.size());
  for (const auto& [sym, path] : f.partial_moves) {
    w.vari(sym);
    w.varu(path.size());
    for (const size_t x : path) {
      w.varu(x);
    }
  }
  w.span(f.doc);
  w.str(f.test_name);
  w.str(f.test_panics);
  w.varu(f.test_tags.size());
  for (const auto& s : f.test_tags) {
    w.str(s);
  }
  if (f.async_function && !as_poll) {
    // G5.0: the operation type (laid out by the async transform) and its poll.
    write_struct_ref(f.async_op);
    write_function(*f.async_poll, true);
  }
}

void AstWriter::write_field(const Field& f) {
  w.str(f.name);
  write_type(f.type);
  w.span(f.span);
  w.b(f.public_symbol);
  w.b(f.package_only);
  w.span(f.doc);
  write_builtin_anns(f.annotations);
  write_user_anns(f.user_annotations);
  w.b(f.has_default);
}

void AstWriter::write_structure(const Structure& s, bool is_program_owned) {
  if (!s.async_fn && (!s.async_slots.empty() || s.async_states != 0)) {
    ok = false;  // a frame layout without its async fn: not an operation type
    return;
  }
  write_fn_ref(s.destructor);
  // `Structure::interface_methods` is persisted in
  // `ProgramTablesBlob::struct_interface_methods` so cross-module stdlib impls
  // (`std.path` -> `StringView impl PathLike`, etc.) survive subset-filtered
  // union-merges.
  if (s.tuple) {
    auto* saved_touched = touched_modules;
    touched_modules =
        nullptr;  // tuple's `generic_unit` is an arbitrary first-creator unit
    if (s.generic_unit && ptrs.unit_to_mod.contains(s.generic_unit)) {
      write_unit_ref(s.generic_unit);
    } else {
      // Pure-stdlib tuple first created by `units[0]`: serialize empty and let
      // `read_structure` assign `fallback_std_unit`.
      w.str("");
    }
    touched_modules = saved_touched;
  } else {
    write_unit_ref(s.generic_unit);
  }
  if (is_program_owned) {
    write_struct_ref(s.instance_of);
  }
  w.varu(s.instance_depth);
  write_fn_ref(s.closure);
  // G5.0: an async fn's operation type: its fn and the frame the async
  // transform laid out (slot value / flag = field indices; flag 0 = none, else
  // index + 1).
  write_fn_ref(s.async_fn);
  w.varu(s.async_states);
  w.varu(s.async_slots.size());
  for (const auto& slot : s.async_slots) {
    w.local_sym(slot.symbol);
    w.varu(slot.value);
    w.varu(slot.flag == SIZE_MAX ? 0 : uint64_t{slot.flag} + 1);
  }
  w.span(s.span);
  w.span(s.doc);
  w.varu(s.fields.size());
  for (const auto& fld : s.fields) {
    write_field(fld);
  }
  write_generic_params(s.generics);
  w.varu(s.written_fields.size());
  for (const auto& wf : s.written_fields) {
    write_type(wf);
  }
  w.varu(s.instance_args.size());
  for (const auto& ia : s.instance_args) {
    write_type(ia);
  }
  write_target_preds(s.target_conditions);
  write_builtin_anns(s.annotations);
  write_user_anns(s.user_annotations);
  w.u8(s.meta_annotation_targets);
  w.varu(s.c_enum_members.size());
  for (const auto& m : s.c_enum_members) {
    w.str(m.name);
    w.str(m.value);
    w.span(m.span);
  }
  w.varu(s.linear_consumers.size());
  for (const auto& lc : s.linear_consumers) {
    w.str(lc);
  }
  w.str(s.name);
  w.str(s.module_name);
  write_type(s.type);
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
  w.varu(flags);
  w.varu(s.share_needs.size());
  for (const uint8_t x : s.share_needs) {
    w.u8(x);
  }
  w.varu(s.transfer_needs.size());
  for (const uint8_t x : s.transfer_needs) {
    w.u8(x);
  }
  w.varu(s.reload_safe_needs.size());
  for (const uint8_t x : s.reload_safe_needs) {
    w.u8(x);
  }
  if (s.not_share) {
    w.span(s.not_share_span);
  }
  if (s.not_transfer) {
    w.span(s.not_transfer_span);
  }
  if (s.not_reload_safe) {
    w.span(s.not_reload_safe_span);
  }
  if (s.not_copy) {
    w.span(s.not_copy_span);
  }
  if (s.promised_copy) {
    w.span(s.promised_copy_span);
    w.varu(s.copy_needs.size());
    for (const uint8_t x : s.copy_needs) {
      w.u8(x);
    }
  }
  if (s.promised_plain) {
    w.span(s.promised_plain_span);
    w.varu(s.plain_needs.size());
    for (const uint8_t x : s.plain_needs) {
      w.u8(x);
    }
  }
  write_cap_formulas(s.cap_formulas);
}

void AstWriter::write_cap_formulas(const CapFormulas& f) {
  const bool valid = f.valid && f.graph != nullptr;
  w.b(valid);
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
  w.varu(local.size());
  for (size_t i = 2; i < local.size(); ++i) {
    const auto& n = local[i];
    w.u8(static_cast<uint8_t>(n.op));
    w.u8(n.prop);
    w.varu(n.param_index);
    w.varu(n.lhs);
    w.varu(n.rhs);
  }
  for (const uint32_t root : f.props) {
    const auto it = remap.find(root);
    w.varu(it != remap.end() ? it->second : 0);
  }
}

void AstWriter::write_enumeration(const Enumeration& e, bool is_program_owned,
                                  const std::string* override_module_name) {
  w.str(e.name);
  w.str(override_module_name ? *override_module_name : e.module_name);
  write_type(e.type);
  w.span(e.span);
  w.b(e.public_symbol);
  write_opt_type(e.repr_type);
  w.span(e.repr_span);
  w.varu(e.variants.size());
  for (const auto& v : e.variants) {
    w.str(v.name);
    w.span(v.span);
    w.varu(v.fields.size());
    for (const auto& f : v.fields) {
      write_field(f);
    }
    w.span(v.doc);
    w.b(v.wraps);
    write_target_preds(v.target_conditions);
    w.b(v.inactive);
    write_user_anns(v.user_annotations);
    write_opt_expr(v.discriminant.get());
    w.b(v.has_discriminant);
    w.wide(v.discriminant_value);
  }
  write_builtin_anns(e.annotations);
  write_user_anns(e.user_annotations);
  write_generic_params(e.generics);
  write_unit_ref(e.generic_unit);
  w.varu(e.written_fields.size());
  for (const auto& wf : e.written_fields) {
    w.varu(wf.size());
    for (const auto& t : wf) {
      write_type(t);
    }
  }
  if (is_program_owned) {
    write_enum_ref(e.instance_of);
  }
  w.varu(e.instance_args.size());
  for (const auto& ia : e.instance_args) {
    write_type(ia);
  }
  w.varu(e.instance_depth);
  write_fn_ref(e.destructor);
  write_target_preds(e.target_conditions);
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
  w.u16(flags);
  w.vari(e.import_phase);
  w.span(e.doc);
  w.varu(e.share_needs.size());
  for (const uint8_t x : e.share_needs) {
    w.u8(x);
  }
  w.varu(e.transfer_needs.size());
  for (const uint8_t x : e.transfer_needs) {
    w.u8(x);
  }
  w.varu(e.reload_safe_needs.size());
  for (const uint8_t x : e.reload_safe_needs) {
    w.u8(x);
  }
  if (e.not_share) {
    w.span(e.not_share_span);
  }
  if (e.not_transfer) {
    w.span(e.not_transfer_span);
  }
  if (e.not_reload_safe) {
    w.span(e.not_reload_safe_span);
  }
  if (e.not_copy) {
    w.span(e.not_copy_span);
  }
  if (e.promised_copy) {
    w.span(e.promised_copy_span);
    w.varu(e.copy_needs.size());
    for (const uint8_t x : e.copy_needs) {
      w.u8(x);
    }
  }
  if (e.promised_plain) {
    w.span(e.promised_plain_span);
    w.varu(e.plain_needs.size());
    for (const uint8_t x : e.plain_needs) {
      w.u8(x);
    }
  }
  write_cap_formulas(e.cap_formulas);
}

void AstWriter::write_assoc_type(const AssociatedType& a) {
  w.str(a.name);
  write_opt_type(a.type);
  w.span(a.span);
  write_opt_type(a.resolved);
  w.b(a.ref);
  w.span(a.doc);
  w.varu(a.head);
  write_generic_params(a.bound);
  w.b(a.bound_resolved);
}

void AstWriter::write_assoc_const(const AssociatedConst& c) {
  w.str(c.name);
  write_type(c.type);
  w.span(c.span);
  w.span(c.doc);
  w.varu(c.head);
  write_opt_type(c.resolved);
}

void AstWriter::write_unit_blob(const Unit& u, bool allow_bypassed_hops) {
  const auto& m = u.module;
  if (!m.embeds.empty() || (!allow_bypassed_hops && !u.embedded.empty()) ||
      !m.condition_blocks.empty()) {
    ok = false;
    return;
  }
  w.str(m.name);
  w.span(m.doc);
  w.b(m.inactive);
  write_target_preds(m.target_conditions);
  w.varu(m.condition_inputs.size());
  for (const auto& ci : m.condition_inputs) {
    w.str(ci);
  }
  w.varu(u.inactive_spans.size());
  for (const auto& sp : u.inactive_spans) {
    w.span(sp);
  }
  w.varu(u.implicit_import_uses.size());
  for (const Module* im : u.implicit_import_uses) {
    write_mod_ref(im);
  }

  // Imports
  w.varu(m.imports.size());
  for (const auto& imp : m.imports) {
    w.str(imp.path);
    w.str(imp.alias);
    w.span(imp.span);
    write_target_preds(imp.target_conditions);
    w.b(imp.public_symbol);
  }

  // Visibility sets
  w.varu(m.std_only.size());
  for (const auto& [k, sp] : m.std_only) {
    w.str(k);
    w.span(sp);
  }
  w.varu(m.pkg_only.size());
  for (const auto& [k, sp] : m.pkg_only) {
    w.str(k);
    w.span(sp);
  }

  // Structures, Enumerations, Interfaces, Functions, Synthesized Methods
  w.varu(m.structures.size());
  for (const auto& s : m.structures) {
    write_structure(s, false);
  }

  w.varu(m.enumerations.size());
  for (const auto& e : m.enumerations) {
    write_enumeration(e, false);
  }

  w.varu(m.interfaces.size());
  for (const auto& iface : m.interfaces) {
    w.str(iface.name);
    w.str(iface.module_name);
    w.span(iface.span);
    w.b(iface.public_symbol);
    write_generic_params(iface.generics);
    w.varu(iface.requirements.size());
    for (const auto& req : iface.requirements) {
      write_function(req);
    }
    w.varu(iface.types.size());
    for (const auto& at : iface.types) {
      write_assoc_type(at);
    }
    w.varu(iface.constants.size());
    for (const auto& ac : iface.constants) {
      write_assoc_const(ac);
    }
    write_target_preds(iface.target_conditions);
    w.b(iface.poisoned);
    w.b(iface.placeholder);
    w.b(iface.unsafe_interface);
    w.span(iface.doc);
    write_builtin_anns(iface.annotations);
  }

  w.varu(m.functions.size());
  for (const auto& f : m.functions) {
    write_function(f);
  }

  w.varu(m.synthesized_methods.size());
  for (const auto& fp : m.synthesized_methods) {
    w.b(fp != nullptr);
    if (fp) {
      write_function(*fp);
    }
  }

  // Constants
  w.varu(m.constants.size());
  for (const auto& c : m.constants) {
    w.str(c.name);
    w.str(c.link_name);
    write_type(c.type);
    write_opt_expr(c.expr.get());
    w.span(c.span);
    w.b(c.public_symbol);
    w.vari(c.symbol);
    write_target_preds(c.target_conditions);
    w.b(c.poisoned);
    w.b(c.placeholder);
    w.b(c.late);
    w.span(c.doc);
  }

  // Aliases
  w.varu(m.aliases.size());
  for (const auto& al : m.aliases) {
    w.str(al.name);
    write_type(al.target);
    w.span(al.span);
    w.b(al.public_symbol);
    write_target_preds(al.target_conditions);
    write_generic_params(al.generics);
    write_opt_type(al.resolved);
    w.b(al.active);
    w.varu(al.level);
    w.varu(al.depth);
    w.varu(al.result_positions);
    w.b(al.poisoned);
    w.b(al.placeholder);
    w.span(al.doc);
  }

  // Globals
  w.varu(m.globals.size());
  for (const auto& g : m.globals) {
    w.str(g.name);
    w.span(g.span);
    write_opt_type(g.annotation);
    write_opt_expr(g.initializer.get());
    write_type(g.type);
    w.str(g.link_name);
    write_target_preds(g.target_conditions);
    write_builtin_anns(g.annotations);
    write_user_anns(g.user_annotations);
    w.u8(g.meta_annotation_targets);
    w.span(g.doc);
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
    w.u16(gflags);
    w.varu(g.size);
    w.varu(g.align);
    w.raw_str(g.image);
  }

  // Statement records
  w.varu(m.statement_records.size());
  for (const auto& sr : m.statement_records) {
    write_type(sr.interface_type);
    write_type(sr.target);
    w.span(sr.span);
    w.span(sr.interface_span);
    w.span(sr.target_span);
    w.varu(sr.types.size());
    for (const auto& at : sr.types) {
      write_assoc_type(at);
    }
    write_target_preds(sr.target_conditions);
    write_generic_params(sr.statement_generics);
    write_opt_type(sr.resolved_target);
    w.b(sr.poisoned);
    w.b(sr.unsafe_marker);
  }

  // Conformances
  w.varu(m.conformances.size());
  for (const auto& cd : m.conformances) {
    write_type(cd.interface_type);
    write_type(cd.target);
    w.span(cd.span);
    w.span(cd.interface_span);
    w.span(cd.target_span);
    w.b(cd.unsafe_marker);
    w.b(cd.negated);
    w.span(cd.statement_span);
    w.b(cd.statement);
    write_target_preds(cd.target_conditions);
    write_generic_params(cd.statement_generics);
    w.span(cd.doc);
    write_opt_type(cd.resolved_target);
    w.b(cd.statement_record.has_value());
    if (cd.statement_record) {
      w.varu(*cd.statement_record);
    }
    w.b(cd.owner.has_value());
    if (cd.owner) {
      w.varu(*cd.owner);
    }
    w.b(cd.owner_enumeration);
    w.b(cd.poisoned);
  }

  // Associated definitions
  w.varu(m.associated_definitions.size());
  for (const auto& ad : m.associated_definitions) {
    write_type(ad.owner);
    write_opt_type(ad.interface);
    w.str(ad.name);
    write_type(ad.type);
    w.span(ad.span);
    write_target_preds(ad.target_conditions);
    write_opt_type(ad.resolved);
    w.b(ad.statement);
    w.b(ad.poisoned);
  }

  // ExplicitOwnerArgs
  w.varu(m.explicit_owner_args.size());
  for (const auto& eo : m.explicit_owner_args) {
    w.str(eo.owner);
    w.str(eo.suggestion);
    w.span(eo.span);
    w.varu(eo.respell.size());
    for (const auto& rs : eo.respell) {
      w.str(rs);
    }
  }

  // Static assertions
  w.varu(m.static_asserts.size());
  for (const auto& sa : m.static_asserts) {
    write_opt_expr(sa.expr.get());
    w.span(sa.span);
    write_target_preds(sa.target_conditions);
  }
}

}  // namespace crux::snapshot_internal
