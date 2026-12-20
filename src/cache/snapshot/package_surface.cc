#include "cache/snapshot/package_surface.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_writer.h"
#include "cache/snapshot/pointer_lookup.h"
#include "cache/surface_dependencies.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "model/unit.h"

namespace crux {

using snapshot_internal::AstWriter;
using snapshot_internal::BinWriter;
using snapshot_internal::PtrLookup;

namespace {

bool is_pkg_exported_name(const Module& m, bool public_symbol,
                          std::string_view name) {
  return public_symbol && !m.is_pkg_only(name);
}

bool is_pkg_exported_fn(const Module& m, const Function& f) {
  return (f.public_symbol && !m.is_pkg_only(f.name)) ||
         f.conformance_statement.has_value();
}

void write_fn_decl_signature(BinWriter& w, AstWriter& aw, const Function& f) {
  w.str(f.name);
  w.str(f.link_name);
  aw.write_builtin_anns(f.annotations);
  aw.write_user_anns(f.user_annotations);
  w.str(f.inline_hint);
  w.str(f.destructor_target);
  w.u8(static_cast<uint8_t>(f.abi));
  w.vari(f.dyn_slot);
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
  w.u8(static_cast<uint8_t>(f.c_abi));
  w.varu(flags);
  aw.write_generic_params(f.generics);
  aw.write_generic_params(f.owner_bounds);
  w.varu(f.owner_generics);
  aw.write_opt_type(f.method_type);
  w.b(f.conformance_statement.has_value());
  if (f.conformance_statement) {
    w.varu(*f.conformance_statement);
  }
  aw.write_opt_type(f.receiver_path);
  aw.write_opt_type(f.conformance_qualifier);
  aw.write_iface_ref(f.bound_interface);
  aw.write_iface_ref(f.dyn_interface);
  aw.write_type(f.result);
  w.varu(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.str(p.name);
    aw.write_type(p.type);
    w.b(p.mutable_binding);
    w.b(p.raw_address);
    w.b(p.params);
    w.b(p.pinning);
  }
  aw.write_target_preds(f.target_conditions);
}

void write_fn_borrow_surface(BinWriter& w, AstWriter& aw, const Function& f) {
  w.str(f.name);
  w.str(f.borrow_from);
  w.varu(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.str(s);
  }
  w.varu(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.varu(x);
  }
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
  w.varu(f.receiver_view_entries.size());
  for (const auto& s : f.receiver_view_entries) {
    w.str(s);
  }
  aw.write_receiver_view(f.exported_receiver_view);
  aw.write_receiver_view(f.inferred_receiver_view);
  aw.write_store_plan(f.store_into);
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
  w.u16(bflags);
  w.varu(f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    w.b(bit);
  }
}

void write_struct_layout_surface(BinWriter& w, AstWriter& aw,
                                 const Program& program, const Structure& s) {
  w.str(s.name);
  w.str(s.module_name);
  aw.write_type(s.type);
  aw.write_generic_params(s.generics);
  w.varu(s.fields.size());
  for (const auto& fld : s.fields) {
    aw.write_type(fld.type);
    aw.write_builtin_anns(fld.annotations);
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
  w.varu(lflags);
  aw.write_builtin_anns(s.annotations);
  if (program.nominal_layouts) {
    if (const auto it = program.nominal_layouts->find(s.type.name.str());
        it != program.nominal_layouts->end()) {
      w.b(true);
      w.varu(it->second.size);
      w.varu(it->second.align);
    } else {
      w.b(false);
    }
  }
  if (program.nominal_depths) {
    if (const auto it = program.nominal_depths->find(s.type.name.str());
        it != program.nominal_depths->end()) {
      w.b(true);
      w.varu(it->second);
    } else {
      w.b(false);
    }
  }
}

void write_enum_layout_surface(BinWriter& w, AstWriter& aw,
                               const Program& program, const Enumeration& e) {
  w.str(e.name);
  w.str(e.module_name);
  aw.write_type(e.type);
  aw.write_generic_params(e.generics);
  aw.write_opt_type(e.repr_type);
  w.b(e.ref_enum);
  w.b(e.linear);
  w.b(e.not_copy);
  w.b(e.promised_copy);
  w.b(e.promised_plain);
  w.varu(e.variants.size());
  for (const auto& v : e.variants) {
    w.str(v.name);
    w.b(v.inactive);
    w.b(v.wraps);
    w.b(v.has_discriminant);
    w.wide(v.discriminant_value);
    w.varu(v.fields.size());
    for (const auto& f : v.fields) {
      aw.write_type(f.type);
    }
  }
  if (program.nominal_layouts) {
    if (const auto it = program.nominal_layouts->find(e.type.name.str());
        it != program.nominal_layouts->end()) {
      w.b(true);
      w.varu(it->second.size);
      w.varu(it->second.align);
    } else {
      w.b(false);
    }
  }
  if (program.nominal_depths) {
    if (const auto it = program.nominal_depths->find(e.type.name.str());
        it != program.nominal_depths->end()) {
      w.b(true);
      w.varu(it->second);
    } else {
      w.b(false);
    }
  }
}

bool fn_contributes_inline_body(const Function& f) {
  return !f.inline_hint.empty() || f.const_fn || !f.generics.empty() ||
         f.default_body_template || f.has_default_body || f.async_function;
}

void scan_ast_deps(
    const Expr& e,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks);

void scan_type_deps(
    const Type& t,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks,
    bool by_value) {
  auto note_pkg = [&](std::string_view pkg, uint8_t bits) {
    if (!pkg.empty() && pkg != self_pkg) {
      masks[std::string(pkg)] |= bits;
    }
  };
  if (!t.name.empty()) {
    if (const auto it = nominal_to_pkg.find(t.name.str());
        it != nominal_to_pkg.end()) {
      uint8_t bits = surface_facet_mask(SurfaceFacet::Decl);
      if (by_value) {
        bits |= surface_facet_mask(SurfaceFacet::Layout);
      }
      if (t.traits && t.traits->parametric) {
        bits |= surface_facet_mask(SurfaceFacet::Inline);
      }
      note_pkg(it->second, bits);
    }
  }
  const bool elem_by_value =
      by_value && !t.reference() && t.form != Type::Pointer;
  if (t.element) {
    scan_type_deps(*t.element, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.error) {
    scan_type_deps(*t.error, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      scan_type_deps(a.type, nominal_to_pkg, self_pkg, masks, true);
    }
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      scan_type_deps(p, nominal_to_pkg, self_pkg, masks, true);
    }
  }
}

void scan_stmt_deps(
    const Stmt& s,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg,
    std::unordered_map<std::string, uint8_t>& masks) {
  if (s.annotation) {
    scan_type_deps(*s.annotation, nominal_to_pkg, self_pkg, masks, true);
  }
  scan_type_deps(s.type, nominal_to_pkg, self_pkg, masks, true);
  if (s.expr) {
    scan_ast_deps(*s.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
  }
  if (s.condition) {
    scan_ast_deps(*s.condition, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
  }
  if (s.place) {
    scan_ast_deps(*s.place, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
  }
  for (const auto& st : s.statements) {
    if (st) {
      scan_stmt_deps(*st, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     self_pkg, masks);
    }
  }
  if (s.body) {
    scan_stmt_deps(*s.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
  }
  if (s.otherwise) {
    scan_stmt_deps(*s.otherwise, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
  }
  if (s.init) {
    scan_stmt_deps(*s.init, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
  }
  if (s.increment) {
    scan_stmt_deps(*s.increment, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
  }
}

void scan_ast_deps(
    const Expr& e,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg,
    std::unordered_map<std::string, uint8_t>& masks) {
  scan_type_deps(e.type, nominal_to_pkg, self_pkg, masks,
                 e.is_place || e.layout_query);
  if (e.cast_type.present()) {
    scan_type_deps(e.cast_type.get(), nominal_to_pkg, self_pkg, masks, true);
  }
  if (e.type_args) {
    for (const auto& ta : *e.type_args) {
      scan_type_deps(ta.type, nominal_to_pkg, self_pkg, masks, true);
    }
  }
  if (e.layout_query && !e.type.name.empty()) {
    if (const auto it = nominal_to_pkg.find(e.type.name.str());
        it != nominal_to_pkg.end() && it->second != self_pkg) {
      masks[it->second] |= surface_facet_mask(SurfaceFacet::Layout);
    }
  }
  if (e.kind == Expr::Kind::Call || e.kind == Expr::Kind::MethodCall) {
    if (!e.link_name.empty()) {
      if (const auto lit = link_to_pkg_inline.find(e.link_name);
          lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
        uint8_t bits = surface_facet_mask(SurfaceFacet::Decl) |
                       surface_facet_mask(SurfaceFacet::BorrowExport);
        if (lit->second.second) {
          bits |= surface_facet_mask(SurfaceFacet::Inline);
        }
        masks[lit->second.first] |= bits;
      }
    }
    if (!e.type.name.empty()) {
      if (const auto it = nominal_to_pkg.find(e.type.name.str());
          it != nominal_to_pkg.end() && it->second != self_pkg) {
        masks[it->second] |= surface_facet_mask(SurfaceFacet::BorrowExport);
      }
    }
    if (e.instance_call && e.instance_call->generic &&
        !e.instance_call->generic->link_name.empty()) {
      if (const auto lit =
              link_to_pkg_inline.find(e.instance_call->generic->link_name);
          lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
        masks[lit->second.first] |=
            surface_facet_mask(SurfaceFacet::Decl) |
            surface_facet_mask(SurfaceFacet::BorrowExport) |
            surface_facet_mask(SurfaceFacet::Inline);
      }
    }
    if (e.bound_interface && !e.bound_interface->module_name.empty()) {
      if (const auto mit = mod_to_pkg.find(e.bound_interface->module_name);
          mit != mod_to_pkg.end() && mit->second != self_pkg) {
        masks[mit->second] |= surface_facet_mask(SurfaceFacet::Decl) |
                              surface_facet_mask(SurfaceFacet::BorrowExport);
      }
    }
    if (e.dyn_interface && !e.dyn_interface->module_name.empty()) {
      if (const auto mit = mod_to_pkg.find(e.dyn_interface->module_name);
          mit != mod_to_pkg.end() && mit->second != self_pkg) {
        masks[mit->second] |= surface_facet_mask(SurfaceFacet::Decl) |
                              surface_facet_mask(SurfaceFacet::BorrowExport);
      }
    }
  }
  for (const auto& a : e.args) {
    if (a) {
      scan_ast_deps(*a, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
    }
  }
  if (e.count) {
    scan_ast_deps(*e.count, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    for (const auto& t : arm->types) {
      scan_type_deps(t, nominal_to_pkg, self_pkg, masks, true);
    }
    for (const auto& vp : arm->values) {
      if (vp.low) {
        scan_ast_deps(*vp.low, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                      self_pkg, masks);
      }
      if (vp.high) {
        scan_ast_deps(*vp.high, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                      self_pkg, masks);
      }
    }
    if (arm->guard) {
      scan_ast_deps(*arm->guard, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
    }
    if (arm->expr) {
      scan_ast_deps(*arm->expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
    }
    if (arm->body) {
      scan_stmt_deps(*arm->body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     self_pkg, masks);
    }
  }
}

// Reachability collector for `compute_package_split_surface`: collects private
// types, constants, and private inline/generic callees referenced by exported
// types, field defaults, or inline/generic/const bodies of `package_id`.
struct PkgReachState {
  std::unordered_map<std::string, std::pair<const Structure*, const Module*>>
      structs_by_name;
  std::unordered_map<std::string, std::pair<const Enumeration*, const Module*>>
      enums_by_name;
  std::unordered_map<std::string, std::pair<const Function*, const Module*>>
      fns_by_link;
  std::unordered_map<const Function*, const Module*> owned_fn_modules;
  std::unordered_map<std::string, std::pair<const Constant*, const Module*>>
      consts_by_link;
  std::unordered_set<const Structure*> visited_structs;
  std::unordered_set<const Enumeration*> visited_enums;
  std::unordered_set<const Function*> visited_fns;
  std::unordered_set<const Constant*> visited_consts;
  std::vector<const Structure*> extra_private_structs;
  std::vector<const Enumeration*> extra_private_enums;
  std::vector<const Function*> extra_private_fns;
  std::vector<const Constant*> extra_private_consts;

  void mark_type(const Type& t);
  void mark_fn(const Function* f, const Module* m = nullptr);
  void mark_const(const Constant* c, const Module* m);
  void mark_expr(const Expr& e);
  void mark_stmt(const Stmt& s);
  void mark_struct(const Structure* s, const Module* m = nullptr) {
    if (!s || !visited_structs.insert(s).second) {
      return;
    }
    const bool exported =
        m ? is_pkg_exported_name(*m, s->public_symbol, s->name)
          : s->public_symbol;
    if (!exported) {
      extra_private_structs.push_back(s);
    }
    for (const auto& f : s->fields) {
      mark_type(f.type);
    }
  }
  void mark_enum(const Enumeration* e, const Module* m = nullptr) {
    if (!e || !visited_enums.insert(e).second) {
      return;
    }
    const bool exported =
        m ? is_pkg_exported_name(*m, e->public_symbol, e->name)
          : e->public_symbol;
    if (!exported) {
      extra_private_enums.push_back(e);
    }
    if (e->repr_type) {
      mark_type(*e->repr_type);
    }
    for (const auto& v : e->variants) {
      for (const auto& f : v.fields) {
        mark_type(f.type);
      }
    }
  }
};

void PkgReachState::mark_const(const Constant* c, const Module* m) {
  if (!c || !visited_consts.insert(c).second) {
    return;
  }
  const bool exported = m ? is_pkg_exported_name(*m, c->public_symbol, c->name)
                          : c->public_symbol;
  if (!exported && !c->name.starts_with("$default$")) {
    extra_private_consts.push_back(c);
  }
  mark_type(c->type);
  if (c->expr) {
    mark_expr(*c->expr);
  }
}

void PkgReachState::mark_type(const Type& t) {
  if (!t.name.empty()) {
    if (const auto sit = structs_by_name.find(t.name.str());
        sit != structs_by_name.end()) {
      mark_struct(sit->second.first, sit->second.second);
    }
    if (const auto eit = enums_by_name.find(t.name.str());
        eit != enums_by_name.end()) {
      mark_enum(eit->second.first, eit->second.second);
    }
  }
  if (t.element) {
    mark_type(*t.element);
  }
  if (t.error) {
    mark_type(*t.error);
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      mark_type(a.type);
      if (a.value) {
        mark_expr(*a.value);
      }
    }
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      mark_type(p);
    }
  }
  if (t.length_expr) {
    mark_expr(*t.length_expr);
  }
}

void PkgReachState::mark_fn(const Function* f, const Module* m) {
  if (!f || !visited_fns.insert(f).second) {
    return;
  }
  const bool exported =
      m ? is_pkg_exported_fn(*m, *f)
        : (f->public_symbol || f->conformance_statement.has_value());
  if (!exported) {
    extra_private_fns.push_back(f);
  }
  mark_type(f->result);
  for (const auto& p : f->parameters) {
    mark_type(p.type);
  }
  if (f->body) {
    mark_stmt(*f->body);
  }
  if (f->async_function && f->async_poll && f->async_poll->body) {
    mark_stmt(*f->async_poll->body);
  }
}

void PkgReachState::mark_expr(const Expr& e) {
  mark_type(e.type);
  if (e.cast_type.present()) {
    mark_type(e.cast_type.get());
  }
  if (e.type_args) {
    for (const auto& a : *e.type_args) {
      mark_type(a.type);
      if (a.value) {
        mark_expr(*a.value);
      }
    }
  }
  if (!e.link_name.empty()) {
    if (const auto fit = fns_by_link.find(e.link_name);
        fit != fns_by_link.end()) {
      mark_fn(fit->second.first, fit->second.second);
    }
    if (const auto cit = consts_by_link.find(e.link_name);
        cit != consts_by_link.end()) {
      mark_const(cit->second.first, cit->second.second);
    }
  }
  if (e.instance_call && e.instance_call->generic) {
    const Function* gen = e.instance_call->generic;
    if (!gen->link_name.empty()) {
      if (const auto fit = fns_by_link.find(gen->link_name);
          fit != fns_by_link.end()) {
        mark_fn(fit->second.first, fit->second.second);
      }
    } else if (const auto oit = owned_fn_modules.find(gen);
               oit != owned_fn_modules.end()) {
      mark_fn(gen, oit->second);
    }
  }
  for (const auto& a : e.args) {
    if (a) {
      mark_expr(*a);
    }
  }
  if (e.count) {
    mark_expr(*e.count);
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    for (const auto& t : arm->types) {
      mark_type(t);
    }
    for (const auto& vp : arm->values) {
      if (vp.low) {
        mark_expr(*vp.low);
      }
      if (vp.high) {
        mark_expr(*vp.high);
      }
    }
    if (arm->guard) {
      mark_expr(*arm->guard);
    }
    if (arm->expr) {
      mark_expr(*arm->expr);
    }
    if (arm->body) {
      mark_stmt(*arm->body);
    }
  }
}

void PkgReachState::mark_stmt(const Stmt& s) {
  if (s.annotation) {
    mark_type(*s.annotation);
  }
  mark_type(s.type);
  if (s.expr) {
    mark_expr(*s.expr);
  }
  if (s.condition) {
    mark_expr(*s.condition);
  }
  if (s.place) {
    mark_expr(*s.place);
  }
  for (const auto& st : s.statements) {
    if (st) {
      mark_stmt(*st);
    }
  }
  if (s.body) {
    mark_stmt(*s.body);
  }
  if (s.otherwise) {
    mark_stmt(*s.otherwise);
  }
  if (s.init) {
    mark_stmt(*s.init);
  }
  if (s.increment) {
    mark_stmt(*s.increment);
  }
}

}  // namespace

SplitSurfaceHash compute_package_split_surface(const Program& program,
                                               std::string_view package_id) {
  std::unordered_set<size_t> owned_set;
  std::vector<size_t> owned_indices;
  for (size_t i = 0; i < program.units.size(); ++i) {
    const auto& u = *program.units[i];
    if (!u.shipped_std && u.package_id == package_id) {
      owned_set.insert(i);
      owned_indices.push_back(i);
    }
  }
  std::sort(
      owned_indices.begin(), owned_indices.end(), [&](size_t a, size_t b) {
        return program.units[a]->module.name < program.units[b]->module.name;
      });

  const PtrLookup ptrs = PtrLookup::build_filtered(program, owned_set, true);

  BinWriter dw;
  dw.skip_spans = true;
  AstWriter daw{dw, ptrs, true};

  BinWriter lw;
  lw.skip_spans = true;
  AstWriter law{lw, ptrs, true};

  BinWriter bw;
  bw.skip_spans = true;
  AstWriter baw{bw, ptrs, true};

  BinWriter iw;
  iw.skip_spans = true;
  iw.normalize_locals = true;
  AstWriter iaw{iw, ptrs, true};

  PkgReachState reach;
  std::unordered_map<std::string, const Constant*> pkg_default_consts;
  for (const size_t idx : owned_indices) {
    const auto& u = *program.units[idx];
    for (const auto& s : u.module.structures) {
      if (!s.type.name.empty()) {
        reach.structs_by_name.emplace(s.type.name.str(),
                                      std::pair{&s, &u.module});
      }
    }
    for (const auto& e : u.module.enumerations) {
      if (!e.type.name.empty()) {
        reach.enums_by_name.emplace(e.type.name.str(),
                                    std::pair{&e, &u.module});
      }
    }
    for (const auto& f : u.module.functions) {
      reach.owned_fn_modules.emplace(&f, &u.module);
      if (!f.link_name.empty()) {
        reach.fns_by_link.emplace(f.link_name, std::pair{&f, &u.module});
      }
    }
    for (const auto& c : u.module.constants) {
      if (!c.link_name.empty()) {
        reach.consts_by_link.emplace(c.link_name, std::pair{&c, &u.module});
      }
      if (c.name.starts_with("$default$")) {
        pkg_default_consts.emplace(u.module.name + "::" + c.name, &c);
      }
    }
  }

  for (const size_t idx : owned_indices) {
    const auto& u = *program.units[idx];
    const auto& m = u.module;
    dw.str(m.name);

    std::vector<const Import*> pub_imports;
    for (const auto& imp : m.imports) {
      if (imp.public_symbol) {
        pub_imports.push_back(&imp);
      }
    }
    dw.varu(pub_imports.size());
    for (const Import* imp : pub_imports) {
      dw.str(imp->path);
      dw.str(imp->alias);
      daw.write_target_preds(imp->target_conditions);
    }

    // 1. Structures (plus field defaults `$default$...`!)
    for (const auto& s : m.structures) {
      if (!is_pkg_exported_name(m, s.public_symbol, s.name)) {
        continue;
      }
      reach.mark_struct(&s, &m);
      dw.str(s.name);
      dw.str(s.module_name);
      daw.write_type(s.type);
      daw.write_generic_params(s.generics);
      bool has_private_fields = false;
      for (const auto& fld : s.fields) {
        if (fld.public_symbol && !fld.package_only) {
          dw.b(true);
          dw.str(fld.name);
          daw.write_type(fld.type);
          dw.b(fld.has_default);
          daw.write_builtin_anns(fld.annotations);
          daw.write_user_anns(fld.user_annotations);
          if (fld.has_default) {
            const auto dkey =
                m.name + "::" + default_constant_name(s.name, fld.name);
            if (const auto cit = pkg_default_consts.find(dkey);
                cit != pkg_default_consts.end() && cit->second) {
              dw.b(true);
              daw.write_type(cit->second->type);
              dw.normalize_locals = true;
              dw.local_sym_map.clear();
              daw.write_opt_expr(cit->second->expr.get());
              dw.local_sym_map.clear();
              dw.normalize_locals = false;
              iw.local_sym_map.clear();
              iaw.write_opt_expr(cit->second->expr.get());
              if (cit->second->expr) {
                reach.mark_expr(*cit->second->expr);
              }
            } else {
              dw.b(false);
            }
          }
        } else {
          has_private_fields = true;
        }
      }
      dw.b(false);
      dw.b(has_private_fields);
      dw.b(s.c_layout);
      dw.b(s.c_union);
      dw.b(s.ref_struct);
      dw.b(s.linear);
      dw.b(s.distinct);
      dw.b(s.c_enum);
      dw.b(s.c_opaque);
      daw.write_builtin_anns(s.annotations);
      daw.write_user_anns(s.user_annotations);

      write_struct_layout_surface(lw, law, program, s);

      bw.str(s.name);
      uint16_t sb = 0;
      if (s.linear) {
        sb |= (1u << 0);
      }
      if (s.unsafe_share) {
        sb |= (1u << 1);
      }
      if (s.unsafe_transfer) {
        sb |= (1u << 2);
      }
      if (s.unsafe_reload_safe) {
        sb |= (1u << 3);
      }
      if (s.not_share) {
        sb |= (1u << 4);
      }
      if (s.not_transfer) {
        sb |= (1u << 5);
      }
      if (s.not_reload_safe) {
        sb |= (1u << 6);
      }
      if (s.not_copy) {
        sb |= (1u << 7);
      }
      if (s.promised_copy) {
        sb |= (1u << 8);
      }
      if (s.promised_plain) {
        sb |= (1u << 9);
      }
      bw.u16(sb);
      baw.write_fn_ref(s.destructor);
      baw.write_cap_formulas(s.cap_formulas);
    }

    // 2. Enumerations
    for (const auto& e : m.enumerations) {
      if (!is_pkg_exported_name(m, e.public_symbol, e.name)) {
        continue;
      }
      reach.mark_enum(&e, &m);
      dw.str(e.name);
      dw.str(e.module_name);
      daw.write_type(e.type);
      daw.write_opt_type(e.repr_type);
      daw.write_generic_params(e.generics);
      dw.b(e.ref_enum);
      dw.b(e.linear);
      dw.varu(e.variants.size());
      for (const auto& v : e.variants) {
        dw.str(v.name);
        dw.b(v.wraps);
        dw.b(v.inactive);
        dw.b(v.has_discriminant);
        dw.wide(v.discriminant_value);
        dw.varu(v.fields.size());
        for (const auto& f : v.fields) {
          dw.str(f.name);
          daw.write_type(f.type);
        }
        daw.write_user_anns(v.user_annotations);
      }
      daw.write_builtin_anns(e.annotations);
      daw.write_user_anns(e.user_annotations);

      write_enum_layout_surface(lw, law, program, e);

      bw.str(e.name);
      uint16_t eb = 0;
      if (e.linear) {
        eb |= (1u << 0);
      }
      if (e.unsafe_share) {
        eb |= (1u << 1);
      }
      if (e.unsafe_transfer) {
        eb |= (1u << 2);
      }
      if (e.unsafe_reload_safe) {
        eb |= (1u << 3);
      }
      if (e.not_share) {
        eb |= (1u << 4);
      }
      if (e.not_transfer) {
        eb |= (1u << 5);
      }
      if (e.not_reload_safe) {
        eb |= (1u << 6);
      }
      if (e.not_copy) {
        eb |= (1u << 7);
      }
      if (e.promised_copy) {
        eb |= (1u << 8);
      }
      if (e.promised_plain) {
        eb |= (1u << 9);
      }
      bw.u16(eb);
      baw.write_fn_ref(e.destructor);
      baw.write_cap_formulas(e.cap_formulas);
    }

    // 3. Interfaces
    for (const auto& iface : m.interfaces) {
      if (!is_pkg_exported_name(m, iface.public_symbol, iface.name)) {
        continue;
      }
      dw.str(iface.name);
      dw.str(iface.module_name);
      dw.b(iface.unsafe_interface);
      daw.write_generic_params(iface.generics);
      daw.write_builtin_anns(iface.annotations);
      dw.varu(iface.requirements.size());
      for (const auto& req : iface.requirements) {
        write_fn_decl_signature(dw, daw, req);
        write_fn_borrow_surface(bw, baw, req);
        reach.mark_type(req.result);
        for (const auto& p : req.parameters) {
          reach.mark_type(p.type);
        }
        if (req.has_default_body && req.body) {
          reach.mark_stmt(*req.body);
          dw.normalize_locals = true;
          dw.local_sym_map.clear();
          daw.write_opt_stmt(req.body.get());
          dw.local_sym_map.clear();
          dw.normalize_locals = false;
          iw.local_sym_map.clear();
          iw.str(iface.name);
          iw.str(req.name);
          iaw.write_opt_stmt(req.body.get());
        }
      }
      dw.varu(iface.types.size());
      for (const auto& at : iface.types) {
        dw.str(at.name);
        daw.write_opt_type(at.type);
        dw.b(at.ref);
        daw.write_generic_params(at.bound);
      }
      dw.varu(iface.constants.size());
      for (const auto& ac : iface.constants) {
        dw.str(ac.name);
        daw.write_type(ac.type);
      }
    }

    // 4. Functions (exported signatures vs borrow contract vs
    // inline/generic/const bodies)
    for (const auto& f : m.functions) {
      if (!is_pkg_exported_fn(m, f)) {
        continue;
      }
      write_fn_decl_signature(dw, daw, f);
      write_fn_borrow_surface(bw, baw, f);
      reach.mark_type(f.result);
      for (const auto& p : f.parameters) {
        reach.mark_type(p.type);
      }
      if (fn_contributes_inline_body(f)) {
        reach.visited_fns.insert(&f);
        if (f.body) {
          reach.mark_stmt(*f.body);
        }
        if (f.async_function && f.async_poll && f.async_poll->body) {
          reach.mark_stmt(*f.async_poll->body);
        }
        iw.local_sym_map.clear();
        iw.str(f.name);
        iw.str(f.inline_hint);
        iw.b(f.const_fn);
        iaw.write_generic_params(f.generics);
        iaw.write_opt_stmt(f.body.get());
        if (f.async_function && f.async_poll && f.async_poll->body) {
          iaw.write_opt_stmt(f.async_poll->body.get());
        }
      }
    }

    // 5. Exported constants, aliases, statics
    for (const auto& c : m.constants) {
      if (!is_pkg_exported_name(m, c.public_symbol, c.name)) {
        continue;
      }
      reach.visited_consts.insert(&c);
      reach.mark_type(c.type);
      if (c.expr) {
        reach.mark_expr(*c.expr);
      }
      dw.str(c.name);
      dw.str(c.link_name);
      daw.write_type(c.type);
      iw.local_sym_map.clear();
      iw.str(c.name);
      iaw.write_opt_expr(c.expr.get());
    }
    for (const auto& al : m.aliases) {
      if (!is_pkg_exported_name(m, al.public_symbol, al.name)) {
        continue;
      }
      reach.mark_type(al.target);
      if (al.resolved) {
        reach.mark_type(*al.resolved);
      }
      dw.str(al.name);
      daw.write_type(al.target);
      daw.write_generic_params(al.generics);
      daw.write_opt_type(al.resolved);
    }
    for (const auto& g : m.globals) {
      if (g.is_static && is_pkg_exported_name(m, g.public_symbol, g.name)) {
        reach.mark_type(g.type);
        dw.str(g.name);
        dw.str(g.link_name);
        daw.write_type(g.type);
        dw.b(g.mutable_binding);
      }
    }
  }

  // Hash private types & private helpers reachable from exported
  // generics/inlines/constants.
  std::sort(reach.extra_private_structs.begin(),
            reach.extra_private_structs.end(),
            [](const Structure* a, const Structure* b) {
              return std::tie(a->module_name, a->name) <
                     std::tie(b->module_name, b->name);
            });
  for (const Structure* s : reach.extra_private_structs) {
    write_struct_layout_surface(lw, law, program, *s);
    bw.str(s->module_name);
    bw.str(s->name);
    baw.write_cap_formulas(s->cap_formulas);
    iw.str(s->module_name);
    iw.str(s->name);
    iaw.write_type(s->type);
    iaw.write_generic_params(s->generics);
    for (const auto& fld : s->fields) {
      iw.str(fld.name);
      iaw.write_type(fld.type);
    }
  }
  std::sort(reach.extra_private_enums.begin(), reach.extra_private_enums.end(),
            [](const Enumeration* a, const Enumeration* b) {
              return std::tie(a->module_name, a->name) <
                     std::tie(b->module_name, b->name);
            });
  for (const Enumeration* e : reach.extra_private_enums) {
    write_enum_layout_surface(lw, law, program, *e);
    bw.str(e->module_name);
    bw.str(e->name);
    baw.write_cap_formulas(e->cap_formulas);
    iw.str(e->module_name);
    iw.str(e->name);
    iaw.write_type(e->type);
    iaw.write_generic_params(e->generics);
  }
  std::sort(reach.extra_private_fns.begin(), reach.extra_private_fns.end(),
            [](const Function* a, const Function* b) {
              return std::tie(a->link_name, a->name) <
                     std::tie(b->link_name, b->name);
            });
  for (const Function* f : reach.extra_private_fns) {
    write_fn_decl_signature(iw, iaw, *f);
    write_fn_borrow_surface(bw, baw, *f);
    iw.local_sym_map.clear();
    iaw.write_opt_stmt(f->body.get());
  }
  std::sort(reach.extra_private_consts.begin(),
            reach.extra_private_consts.end(),
            [](const Constant* a, const Constant* b) {
              return std::tie(a->link_name, a->name) <
                     std::tie(b->link_name, b->name);
            });
  for (const Constant* c : reach.extra_private_consts) {
    iw.str(c->name);
    iw.str(c->link_name);
    iaw.write_type(c->type);
    iw.local_sym_map.clear();
    iaw.write_opt_expr(c->expr.get());
  }

  // Include package-owned conformances in decl digest cleanly (sorted by key
  // string).
  std::vector<std::string> conf_keys;
  for (const auto& [k, home] : program.conformance_homes) {
    const auto& [iface, target, args_text] = k;
    const auto mit = ptrs.mod_to_name.find(home);
    if (mit != ptrs.mod_to_name.end() &&
        ptrs.std_modules.contains(mit->second)) {
      const auto iit = ptrs.iface_to_ref.find(iface);
      const std::string_view mod_name =
          iit != ptrs.iface_to_ref.end()
              ? std::string_view(iit->second.module_name)
              : std::string_view();
      const std::string_view iface_name =
          iface ? std::string_view(iface->name) : std::string_view();
      std::string entry_key;
      entry_key.reserve(mod_name.size() + iface_name.size() + target.size() +
                        args_text.size() + mit->second.size() + 5);
      entry_key.append(mod_name);
      entry_key.push_back('|');
      entry_key.append(iface_name);
      entry_key.push_back('|');
      entry_key.append(target);
      entry_key.push_back('|');
      entry_key.append(args_text);
      entry_key.append("|@");
      entry_key.append(mit->second);
      conf_keys.push_back(std::move(entry_key));
    }
  }
  std::sort(conf_keys.begin(), conf_keys.end());
  dw.varu(conf_keys.size());
  for (const auto& k : conf_keys) {
    dw.str(k);
  }

  const std::string decl_bytes = dw.finish_with_strings();
  const std::string layout_bytes = lw.finish_with_strings();
  const std::string borrow_bytes = bw.finish_with_strings();
  const std::string inline_bytes = iw.finish_with_strings();
  return compute_split_surface_hash(decl_bytes, layout_bytes, borrow_bytes,
                                    inline_bytes);
}

bool package_has_replace_bit(const Program& program,
                             std::string_view package_id) {
  for (const auto& u : program.units) {
    if (!u || u->shipped_std || u->package_id != package_id) {
      continue;
    }
    for (const auto& f : u->module.functions) {
      if (!is_pkg_exported_fn(u->module, f)) {
        continue;
      }
      if (std::ranges::any_of(f.replaces_parameters,
                              [](bool b) { return b; })) {
        return true;
      }
    }
  }
  return false;
}

std::optional<std::vector<PackageSnapshotDep>> compute_package_snapshot_deps(
    const Program& program, std::string_view package_id,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states,
    const std::unordered_map<std::string, Digest>& upstream_surface_keys) {
  std::unordered_map<std::string, std::string> mod_to_pkg;
  std::unordered_map<std::string, std::string> nominal_to_pkg;
  std::unordered_map<std::string, const Function*> exported_fns;
  std::unordered_map<std::string, std::pair<std::string, bool>>
      link_to_pkg_inline;
  std::unordered_map<std::string, const Module*> mod_by_name;
  for (const auto& u : program.units) {
    if (!u || u->shipped_std || u->package_id.empty()) {
      continue;
    }
    mod_to_pkg.emplace(u->module.name, u->package_id);
    mod_by_name.emplace(u->module.name, &u->module);
    for (const auto& s : u->module.structures) {
      if (!s.type.name.empty()) {
        nominal_to_pkg.emplace(s.type.name.str(), u->package_id);
      }
    }
    for (const auto& e : u->module.enumerations) {
      if (!e.type.name.empty()) {
        nominal_to_pkg.emplace(e.type.name.str(), u->package_id);
      }
    }
    for (const auto& f : u->module.functions) {
      exported_fns.emplace(u->module.name + "::" + f.name, &f);
      if (!f.link_name.empty()) {
        link_to_pkg_inline.emplace(
            f.link_name,
            std::pair{u->package_id, fn_contributes_inline_body(f)});
      }
    }
  }

  std::unordered_map<std::string, uint8_t> dep_masks;
  for (const auto& u : program.units) {
    if (!u || u->shipped_std || u->package_id != package_id) {
      continue;
    }
    for (const auto& [_, dep_idx] : u->imports) {
      if (dep_idx < program.units.size()) {
        const auto& du = *program.units[dep_idx];
        if (!du.shipped_std && !du.package_id.empty() &&
            du.package_id != package_id) {
          dep_masks[du.package_id] |= surface_facet_mask(SurfaceFacet::Decl);
        }
      }
    }
    for (const auto& [_, sym] : u->imported_symbols) {
      if (sym.unit >= program.units.size()) {
        continue;
      }
      const auto& du = *program.units[sym.unit];
      if (du.shipped_std || du.package_id.empty() ||
          du.package_id == package_id) {
        continue;
      }
      uint8_t& mask = dep_masks[du.package_id];
      mask |= surface_facet_mask(SurfaceFacet::Decl);
      if (sym.kind == Unit::ImportedSymbol::Function) {
        mask |= surface_facet_mask(SurfaceFacet::BorrowExport);
        if (const auto fit =
                exported_fns.find(du.module.name + "::" + sym.name);
            fit != exported_fns.end() &&
            fn_contributes_inline_body(*fit->second)) {
          mask |= surface_facet_mask(SurfaceFacet::Inline);
        }
      } else if (sym.kind == Unit::ImportedSymbol::Constant) {
        mask |= surface_facet_mask(SurfaceFacet::Inline);
      } else if (sym.kind == Unit::ImportedSymbol::Structure) {
        for (const auto& st : du.module.structures) {
          if (st.name == sym.name && !st.generics.empty()) {
            mask |= surface_facet_mask(SurfaceFacet::Inline);
          }
        }
      } else if (sym.kind == Unit::ImportedSymbol::Enumeration) {
        for (const auto& en : du.module.enumerations) {
          if (en.name == sym.name && !en.generics.empty()) {
            mask |= surface_facet_mask(SurfaceFacet::Inline);
          }
        }
      }
    }
    for (const auto& s : u->module.structures) {
      for (const auto& fld : s.fields) {
        scan_type_deps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
      }
    }
    for (const auto& e : u->module.enumerations) {
      for (const auto& v : e.variants) {
        for (const auto& fld : v.fields) {
          scan_type_deps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
        }
      }
    }
    for (const auto& f : u->module.functions) {
      for (const auto& p : f.parameters) {
        scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
      }
      scan_type_deps(f.result, nominal_to_pkg, package_id, dep_masks, true);
      if (f.body) {
        scan_stmt_deps(*f.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                       package_id, dep_masks);
      }
    }
    for (const auto& sm : u->module.synthesized_methods) {
      if (!sm) {
        continue;
      }
      for (const auto& p : sm->parameters) {
        scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
      }
      scan_type_deps(sm->result, nominal_to_pkg, package_id, dep_masks, true);
      if (sm->body) {
        scan_stmt_deps(*sm->body, mod_to_pkg, nominal_to_pkg,
                       link_to_pkg_inline, package_id, dep_masks);
      }
    }
    for (const auto& iface : u->module.interfaces) {
      for (const auto& req : iface.requirements) {
        for (const auto& p : req.parameters) {
          scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
        }
        scan_type_deps(req.result, nominal_to_pkg, package_id, dep_masks, true);
        if (req.body) {
          scan_stmt_deps(*req.body, mod_to_pkg, nominal_to_pkg,
                         link_to_pkg_inline, package_id, dep_masks);
        }
      }
      for (const auto& at : iface.types) {
        if (at.type) {
          scan_type_deps(*at.type, nominal_to_pkg, package_id, dep_masks, true);
        }
        if (at.resolved) {
          scan_type_deps(*at.resolved, nominal_to_pkg, package_id, dep_masks,
                         true);
        }
      }
      for (const auto& ac : iface.constants) {
        scan_type_deps(ac.type, nominal_to_pkg, package_id, dep_masks, true);
        if (ac.resolved) {
          scan_type_deps(*ac.resolved, nominal_to_pkg, package_id, dep_masks,
                         true);
        }
      }
    }
    for (const auto& c : u->module.constants) {
      scan_type_deps(c.type, nominal_to_pkg, package_id, dep_masks, true);
      if (c.expr) {
        scan_ast_deps(*c.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                      package_id, dep_masks);
      }
    }
    for (const auto& al : u->module.aliases) {
      scan_type_deps(al.target, nominal_to_pkg, package_id, dep_masks, true);
      if (al.resolved) {
        scan_type_deps(*al.resolved, nominal_to_pkg, package_id, dep_masks,
                       true);
      }
    }
    for (const auto& g : u->module.globals) {
      if (g.annotation) {
        scan_type_deps(*g.annotation, nominal_to_pkg, package_id, dep_masks,
                       true);
      }
      scan_type_deps(g.type, nominal_to_pkg, package_id, dep_masks, true);
      if (g.initializer) {
        scan_ast_deps(*g.initializer, mod_to_pkg, nominal_to_pkg,
                      link_to_pkg_inline, package_id, dep_masks);
      }
    }
  }

  // Note any call expr whose resolved callee in `exported_fns` / unit functions
  // contributes inline.
  std::vector<PackageSnapshotDep> out;
  out.reserve(dep_masks.size());
  for (const auto& [dep_id, mask] : dep_masks) {
    const auto st_it = upstream_states.find(dep_id);
    if (st_it == upstream_states.end()) {
      // A source-only upstream has no surface to validate on the next build.
      // Skipping this edge would leave the downstream snapshot reusable
      // forever.
      return std::nullopt;
    }
    PackageSnapshotDep dep;
    dep.package_id = dep_id;
    if (const auto kit = upstream_surface_keys.find(dep_id);
        kit != upstream_surface_keys.end()) {
      dep.surface_key = kit->second;
    }
    dep.consumed_mask = mask ? mask : surface_facet_mask(SurfaceFacet::Decl);
    dep.replace_bit = st_it->second.second;
    dep.surface = st_it->second.first;
    out.push_back(std::move(dep));
  }
  std::sort(out.begin(), out.end(),
            [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
              return a.package_id < b.package_id;
            });
  return out;
}

}  // namespace crux
