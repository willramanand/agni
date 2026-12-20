#include "cache/snapshot/PackageSurfaceInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_writer.h"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::snapshot_internal {

void WriteFnDeclSignature(BinWriter& w, AstWriter& aw, const Function& f) {
  w.WriteString(f.name);
  w.WriteString(f.link_name);
  aw.WriteBuiltinAnns(f.annotations);
  aw.WriteUserAnns(f.user_annotations);
  w.WriteString(f.inline_hint);
  w.WriteString(f.destructor_target);
  w.WriteU8(static_cast<uint8_t>(f.abi));
  w.WriteVarInt(f.dyn_slot);
  uint64_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint64_t{1} << bit);
    }
  };
  set_bit(0, f.c_variadic);
  set_bit(1, f.public_symbol);
  set_bit(2, f.receiver);
  set_bit(3, f.unsafe_function);
  set_bit(4, f.const_fn);
  set_bit(5, f.const_ready);
  set_bit(6, f.never_result);
  set_bit(7, f.async_function);
  set_bit(9, f.default_body_template);
  set_bit(10, f.has_default_body);
  w.WriteU8(static_cast<uint8_t>(f.c_abi));
  w.WriteVarUint(flags);
  aw.WriteGenericParams(f.generics);
  aw.WriteGenericParams(f.owner_bounds);
  w.WriteVarUint(f.owner_generics);
  aw.WriteOptType(f.method_type);
  w.WriteBool(f.conformance_statement.has_value());
  if (f.conformance_statement) {
    w.WriteVarUint(*f.conformance_statement);
  }
  aw.WriteOptType(f.receiver_path);
  aw.WriteOptType(f.conformance_qualifier);
  aw.WriteIfaceRef(f.bound_interface);
  aw.WriteIfaceRef(f.dyn_interface);
  aw.WriteType(f.result);
  w.WriteVarUint(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.WriteString(p.name);
    aw.WriteType(p.type);
    w.WriteBool(p.mutable_binding);
    w.WriteBool(p.raw_address);
    w.WriteBool(p.params);
    w.WriteBool(p.pinning);
  }
  aw.WriteTargetPreds(f.target_conditions);
}

void WriteFnBorrowSurface(BinWriter& w, AstWriter& aw, const Function& f) {
  w.WriteString(f.name);
  w.WriteString(f.borrow_from);
  w.WriteVarUint(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.WriteVarUint(x);
  }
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
  w.WriteVarUint(f.receiver_view_entries.size());
  for (const auto& s : f.receiver_view_entries) {
    w.WriteString(s);
  }
  aw.WriteReceiverView(f.exported_receiver_view);
  aw.WriteReceiverView(f.inferred_receiver_view);
  aw.WriteStorePlan(f.store_into);
  uint16_t bflags = 0;
  if (f.borrow_carried) {
    bflags |= (1u << 0);
  }
  if (f.linear_consumer) {
    bflags |= (1u << 1);
  }
  if (f.fresh_loan) {
    bflags |= (1u << 2);
  }
  if (f.carried_view) {
    bflags |= (1u << 3);
  }
  if (f.store_result) {
    bflags |= (1u << 4);
  }
  if (f.scoped_spawn) {
    bflags |= (1u << 5);
  }
  if (f.scope_entry) {
    bflags |= (1u << 6);
  }
  w.WriteU16(bflags);
  w.WriteVarUint(f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    w.WriteBool(bit);
  }
}

void WriteStructLayoutSurface(BinWriter& w, AstWriter& aw,
                              const Program& program, const Structure& s) {
  w.WriteString(s.name);
  w.WriteString(s.module_name);
  aw.WriteType(s.type);
  aw.WriteGenericParams(s.generics);
  w.WriteVarUint(s.fields.size());
  for (const auto& fld : s.fields) {
    aw.WriteType(fld.type);
    aw.WriteBuiltinAnns(fld.annotations);
  }
  uint32_t lflags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      lflags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, s.c_layout);
  set_bit(1, s.c_union);
  set_bit(2, s.c_enum);
  set_bit(3, s.c_opaque);
  set_bit(4, s.ref_struct);
  set_bit(5, s.linear);
  set_bit(6, s.distinct);
  set_bit(7, s.not_copy);
  set_bit(8, s.promised_copy);
  set_bit(9, s.promised_plain);
  w.WriteVarUint(lflags);
  aw.WriteBuiltinAnns(s.annotations);
  if (program.nominal_layouts) {
    if (const auto it = program.nominal_layouts->find(s.type.name.str());
        it != program.nominal_layouts->end()) {
      w.WriteBool(true);
      w.WriteVarUint(it->second.size);
      w.WriteVarUint(it->second.align);
    } else {
      w.WriteBool(false);
    }
  }
  if (program.nominal_depths) {
    if (const auto it = program.nominal_depths->find(s.type.name.str());
        it != program.nominal_depths->end()) {
      w.WriteBool(true);
      w.WriteVarUint(it->second);
    } else {
      w.WriteBool(false);
    }
  }
}

void WriteEnumLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program,
                            const Enumeration& e) {
  w.WriteString(e.name);
  w.WriteString(e.module_name);
  aw.WriteType(e.type);
  aw.WriteGenericParams(e.generics);
  aw.WriteOptType(e.repr_type);
  w.WriteBool(e.ref_enum);
  w.WriteBool(e.linear);
  w.WriteBool(e.not_copy);
  w.WriteBool(e.promised_copy);
  w.WriteBool(e.promised_plain);
  w.WriteVarUint(e.variants.size());
  for (const auto& v : e.variants) {
    w.WriteString(v.name);
    w.WriteBool(v.inactive);
    w.WriteBool(v.wraps);
    w.WriteBool(v.has_discriminant);
    w.WriteWide(v.discriminant_value);
    w.WriteVarUint(v.fields.size());
    for (const auto& f : v.fields) {
      aw.WriteType(f.type);
    }
  }
  if (program.nominal_layouts) {
    if (const auto it = program.nominal_layouts->find(e.type.name.str());
        it != program.nominal_layouts->end()) {
      w.WriteBool(true);
      w.WriteVarUint(it->second.size);
      w.WriteVarUint(it->second.align);
    } else {
      w.WriteBool(false);
    }
  }
  if (program.nominal_depths) {
    if (const auto it = program.nominal_depths->find(e.type.name.str());
        it != program.nominal_depths->end()) {
      w.WriteBool(true);
      w.WriteVarUint(it->second);
    } else {
      w.WriteBool(false);
    }
  }
}

void PkgReachState::MarkStruct(const Structure* s, const Module* m) {
  if (!s || !visited_structs.insert(s).second) {
    return;
  }
  const bool exported =
      m ? IsPkgExportedName(*m, s->public_symbol, s->name) : s->public_symbol;
  if (!exported) {
    extra_private_structs.push_back(s);
  }
  for (const auto& f : s->fields) {
    MarkType(f.type);
  }
}

void PkgReachState::MarkEnum(const Enumeration* e, const Module* m) {
  if (!e || !visited_enums.insert(e).second) {
    return;
  }
  const bool exported =
      m ? IsPkgExportedName(*m, e->public_symbol, e->name) : e->public_symbol;
  if (!exported) {
    extra_private_enums.push_back(e);
  }
  if (e->repr_type) {
    MarkType(*e->repr_type);
  }
  for (const auto& v : e->variants) {
    for (const auto& f : v.fields) {
      MarkType(f.type);
    }
  }
}

void PkgReachState::MarkConst(const Constant* c, const Module* m) {
  if (!c || !visited_consts.insert(c).second) {
    return;
  }
  const bool exported =
      m ? IsPkgExportedName(*m, c->public_symbol, c->name) : c->public_symbol;
  if (!exported && !c->name.starts_with("$default$")) {
    extra_private_consts.push_back(c);
  }
  MarkType(c->type);
  if (c->expr) {
    MarkExpr(*c->expr);
  }
}

void PkgReachState::MarkType(const Type& t) {
  if (!t.name.empty()) {
    if (const auto sit = structs_by_name.find(t.name.str());
        sit != structs_by_name.end()) {
      MarkStruct(sit->second.first, sit->second.second);
    }
    if (const auto eit = enums_by_name.find(t.name.str());
        eit != enums_by_name.end()) {
      MarkEnum(eit->second.first, eit->second.second);
    }
  }
  if (t.element) {
    MarkType(*t.element);
  }
  if (t.error) {
    MarkType(*t.error);
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      MarkType(a.type);
      if (a.value) {
        MarkExpr(*a.value);
      }
    }
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      MarkType(p);
    }
  }
  if (t.length_expr) {
    MarkExpr(*t.length_expr);
  }
}

void PkgReachState::MarkFn(const Function* f, const Module* m) {
  if (!f || !visited_fns.insert(f).second) {
    return;
  }
  const bool exported =
      m ? IsPkgExportedFn(*m, *f)
        : (f->public_symbol || f->conformance_statement.has_value());
  if (!exported) {
    extra_private_fns.push_back(f);
  }
  MarkType(f->result);
  for (const auto& p : f->parameters) {
    MarkType(p.type);
  }
  if (f->body) {
    MarkStmt(*f->body);
  }
  if (f->async_function && f->async_poll && f->async_poll->body) {
    MarkStmt(*f->async_poll->body);
  }
}

void PkgReachState::MarkExpr(const Expr& e) {
  MarkType(e.type);
  if (e.cast_type.present()) {
    MarkType(e.cast_type.get());
  }
  if (e.type_args) {
    for (const auto& a : *e.type_args) {
      MarkType(a.type);
      if (a.value) {
        MarkExpr(*a.value);
      }
    }
  }
  if (!e.link_name.Empty()) {
    if (const auto fit = fns_by_link.find(e.link_name);
        fit != fns_by_link.end()) {
      MarkFn(fit->second.first, fit->second.second);
    }
    if (const auto cit = consts_by_link.find(e.link_name);
        cit != consts_by_link.end()) {
      MarkConst(cit->second.first, cit->second.second);
    }
  }
  if (e.instance_call && e.instance_call->generic) {
    const Function* gen = e.instance_call->generic;
    if (!gen->link_name.empty()) {
      if (const auto fit = fns_by_link.find(gen->link_name);
          fit != fns_by_link.end()) {
        MarkFn(fit->second.first, fit->second.second);
      }
    } else if (const auto oit = owned_fn_modules.find(gen);
               oit != owned_fn_modules.end()) {
      MarkFn(gen, oit->second);
    }
  }
  for (const auto& a : e.args) {
    if (a) {
      MarkExpr(*a);
    }
  }
  if (e.count) {
    MarkExpr(*e.count);
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    for (const auto& t : arm->types) {
      MarkType(t);
    }
    for (const auto& vp : arm->values) {
      if (vp.low) {
        MarkExpr(*vp.low);
      }
      if (vp.high) {
        MarkExpr(*vp.high);
      }
    }
    if (arm->guard) {
      MarkExpr(*arm->guard);
    }
    if (arm->expr) {
      MarkExpr(*arm->expr);
    }
    if (arm->body) {
      MarkStmt(*arm->body);
    }
  }
}

void PkgReachState::MarkStmt(const Stmt& s) {
  if (s.annotation) {
    MarkType(*s.annotation);
  }
  MarkType(s.type);
  if (s.expr) {
    MarkExpr(*s.expr);
  }
  if (s.condition) {
    MarkExpr(*s.condition);
  }
  if (s.place) {
    MarkExpr(*s.place);
  }
  for (const auto& st : s.statements) {
    if (st) {
      MarkStmt(*st);
    }
  }
  if (s.body) {
    MarkStmt(*s.body);
  }
  if (s.otherwise) {
    MarkStmt(*s.otherwise);
  }
  if (s.init) {
    MarkStmt(*s.init);
  }
  if (s.increment) {
    MarkStmt(*s.increment);
  }
}

}  // namespace Agni::snapshot_internal
