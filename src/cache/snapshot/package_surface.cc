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

bool IsPkgExportedName(const Module& m, bool public_symbol,
                       std::string_view name) {
  return public_symbol && !m.is_pkg_only(name);
}

bool IsPkgExportedFn(const Module& m, const Function& f) {
  return (f.public_symbol && !m.is_pkg_only(f.name)) ||
         f.conformance_statement.has_value();
}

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

bool FnContributesInlineBody(const Function& f) {
  return !f.inline_hint.empty() || f.const_fn || !f.generics.empty() ||
         f.default_body_template || f.has_default_body || f.async_function;
}

void ScanAstDeps(
    const Expr& e,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks);

void ScanTypeDeps(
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
    ScanTypeDeps(*t.element, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.error) {
    ScanTypeDeps(*t.error, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      ScanTypeDeps(a.type, nominal_to_pkg, self_pkg, masks, true);
    }
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      ScanTypeDeps(p, nominal_to_pkg, self_pkg, masks, true);
    }
  }
}

void ScanStmtDeps(
    const Stmt& s,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg,
    std::unordered_map<std::string, uint8_t>& masks) {
  if (s.annotation) {
    ScanTypeDeps(*s.annotation, nominal_to_pkg, self_pkg, masks, true);
  }
  ScanTypeDeps(s.type, nominal_to_pkg, self_pkg, masks, true);
  if (s.expr) {
    ScanAstDeps(*s.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  if (s.condition) {
    ScanAstDeps(*s.condition, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  if (s.place) {
    ScanAstDeps(*s.place, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  for (const auto& st : s.statements) {
    if (st) {
      ScanStmtDeps(*st, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
    }
  }
  if (s.body) {
    ScanStmtDeps(*s.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.otherwise) {
    ScanStmtDeps(*s.otherwise, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.init) {
    ScanStmtDeps(*s.init, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.increment) {
    ScanStmtDeps(*s.increment, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
}

void ScanAstDeps(
    const Expr& e,
    const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>&
        link_to_pkg_inline,
    std::string_view self_pkg,
    std::unordered_map<std::string, uint8_t>& masks) {
  ScanTypeDeps(e.type, nominal_to_pkg, self_pkg, masks,
               e.is_place || e.layout_query);
  if (e.cast_type.present()) {
    ScanTypeDeps(e.cast_type.get(), nominal_to_pkg, self_pkg, masks, true);
  }
  if (e.type_args) {
    for (const auto& ta : *e.type_args) {
      ScanTypeDeps(ta.type, nominal_to_pkg, self_pkg, masks, true);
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
      ScanAstDeps(*a, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                  masks);
    }
  }
  if (e.count) {
    ScanAstDeps(*e.count, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    for (const auto& t : arm->types) {
      ScanTypeDeps(t, nominal_to_pkg, self_pkg, masks, true);
    }
    for (const auto& vp : arm->values) {
      if (vp.low) {
        ScanAstDeps(*vp.low, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
      }
      if (vp.high) {
        ScanAstDeps(*vp.high, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
      }
    }
    if (arm->guard) {
      ScanAstDeps(*arm->guard, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
    }
    if (arm->expr) {
      ScanAstDeps(*arm->expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
    }
    if (arm->body) {
      ScanStmtDeps(*arm->body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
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

  void MarkType(const Type& t);
  void MarkFn(const Function* f, const Module* m = nullptr);
  void MarkConst(const Constant* c, const Module* m);
  void MarkExpr(const Expr& e);
  void MarkStmt(const Stmt& s);
  void MarkStruct(const Structure* s, const Module* m = nullptr) {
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
  void MarkEnum(const Enumeration* e, const Module* m = nullptr) {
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
};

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
  if (!e.link_name.empty()) {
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

  const PtrLookup ptrs = PtrLookup::BuildFiltered(program, owned_set, true);

  BinWriter dw;
  dw.skip_spans_ = true;
  AstWriter daw{dw, ptrs, true};

  BinWriter lw;
  lw.skip_spans_ = true;
  AstWriter law{lw, ptrs, true};

  BinWriter bw;
  bw.skip_spans_ = true;
  AstWriter baw{bw, ptrs, true};

  BinWriter iw;
  iw.skip_spans_ = true;
  iw.normalize_locals_ = true;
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
    dw.WriteString(m.name);

    std::vector<const Import*> pub_imports;
    for (const auto& imp : m.imports) {
      if (imp.public_symbol) {
        pub_imports.push_back(&imp);
      }
    }
    dw.WriteVarUint(pub_imports.size());
    for (const Import* imp : pub_imports) {
      dw.WriteString(imp->path);
      dw.WriteString(imp->alias);
      daw.WriteTargetPreds(imp->target_conditions);
    }

    // 1. Structures (plus field defaults `$default$...`!)
    for (const auto& s : m.structures) {
      if (!IsPkgExportedName(m, s.public_symbol, s.name)) {
        continue;
      }
      reach.MarkStruct(&s, &m);
      dw.WriteString(s.name);
      dw.WriteString(s.module_name);
      daw.WriteType(s.type);
      daw.WriteGenericParams(s.generics);
      bool has_private_fields = false;
      for (const auto& fld : s.fields) {
        if (fld.public_symbol && !fld.package_only) {
          dw.WriteBool(true);
          dw.WriteString(fld.name);
          daw.WriteType(fld.type);
          dw.WriteBool(fld.has_default);
          daw.WriteBuiltinAnns(fld.annotations);
          daw.WriteUserAnns(fld.user_annotations);
          if (fld.has_default) {
            const auto dkey =
                m.name + "::" + default_constant_name(s.name, fld.name);
            if (const auto cit = pkg_default_consts.find(dkey);
                cit != pkg_default_consts.end() && cit->second) {
              dw.WriteBool(true);
              daw.WriteType(cit->second->type);
              dw.normalize_locals_ = true;
              dw.local_sym_map_.clear();
              daw.WriteOptExpr(cit->second->expr.get());
              dw.local_sym_map_.clear();
              dw.normalize_locals_ = false;
              iw.local_sym_map_.clear();
              iaw.WriteOptExpr(cit->second->expr.get());
              if (cit->second->expr) {
                reach.MarkExpr(*cit->second->expr);
              }
            } else {
              dw.WriteBool(false);
            }
          }
        } else {
          has_private_fields = true;
        }
      }
      dw.WriteBool(false);
      dw.WriteBool(has_private_fields);
      dw.WriteBool(s.c_layout);
      dw.WriteBool(s.c_union);
      dw.WriteBool(s.ref_struct);
      dw.WriteBool(s.linear);
      dw.WriteBool(s.distinct);
      dw.WriteBool(s.c_enum);
      dw.WriteBool(s.c_opaque);
      daw.WriteBuiltinAnns(s.annotations);
      daw.WriteUserAnns(s.user_annotations);

      WriteStructLayoutSurface(lw, law, program, s);

      bw.WriteString(s.name);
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
      bw.WriteU16(sb);
      baw.WriteFnRef(s.destructor);
      baw.WriteCapFormulas(s.cap_formulas);
    }

    // 2. Enumerations
    for (const auto& e : m.enumerations) {
      if (!IsPkgExportedName(m, e.public_symbol, e.name)) {
        continue;
      }
      reach.MarkEnum(&e, &m);
      dw.WriteString(e.name);
      dw.WriteString(e.module_name);
      daw.WriteType(e.type);
      daw.WriteOptType(e.repr_type);
      daw.WriteGenericParams(e.generics);
      dw.WriteBool(e.ref_enum);
      dw.WriteBool(e.linear);
      dw.WriteVarUint(e.variants.size());
      for (const auto& v : e.variants) {
        dw.WriteString(v.name);
        dw.WriteBool(v.wraps);
        dw.WriteBool(v.inactive);
        dw.WriteBool(v.has_discriminant);
        dw.WriteWide(v.discriminant_value);
        dw.WriteVarUint(v.fields.size());
        for (const auto& f : v.fields) {
          dw.WriteString(f.name);
          daw.WriteType(f.type);
        }
        daw.WriteUserAnns(v.user_annotations);
      }
      daw.WriteBuiltinAnns(e.annotations);
      daw.WriteUserAnns(e.user_annotations);

      WriteEnumLayoutSurface(lw, law, program, e);

      bw.WriteString(e.name);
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
      bw.WriteU16(eb);
      baw.WriteFnRef(e.destructor);
      baw.WriteCapFormulas(e.cap_formulas);
    }

    // 3. Interfaces
    for (const auto& iface : m.interfaces) {
      if (!IsPkgExportedName(m, iface.public_symbol, iface.name)) {
        continue;
      }
      dw.WriteString(iface.name);
      dw.WriteString(iface.module_name);
      dw.WriteBool(iface.unsafe_interface);
      daw.WriteGenericParams(iface.generics);
      daw.WriteBuiltinAnns(iface.annotations);
      dw.WriteVarUint(iface.requirements.size());
      for (const auto& req : iface.requirements) {
        WriteFnDeclSignature(dw, daw, req);
        WriteFnBorrowSurface(bw, baw, req);
        reach.MarkType(req.result);
        for (const auto& p : req.parameters) {
          reach.MarkType(p.type);
        }
        if (req.has_default_body && req.body) {
          reach.MarkStmt(*req.body);
          dw.normalize_locals_ = true;
          dw.local_sym_map_.clear();
          daw.WriteOptStmt(req.body.get());
          dw.local_sym_map_.clear();
          dw.normalize_locals_ = false;
          iw.local_sym_map_.clear();
          iw.WriteString(iface.name);
          iw.WriteString(req.name);
          iaw.WriteOptStmt(req.body.get());
        }
      }
      dw.WriteVarUint(iface.types.size());
      for (const auto& at : iface.types) {
        dw.WriteString(at.name);
        daw.WriteOptType(at.type);
        dw.WriteBool(at.ref);
        daw.WriteGenericParams(at.bound);
      }
      dw.WriteVarUint(iface.constants.size());
      for (const auto& ac : iface.constants) {
        dw.WriteString(ac.name);
        daw.WriteType(ac.type);
      }
    }

    // 4. Functions (exported signatures vs borrow contract vs
    // inline/generic/const bodies)
    for (const auto& f : m.functions) {
      if (!IsPkgExportedFn(m, f)) {
        continue;
      }
      WriteFnDeclSignature(dw, daw, f);
      WriteFnBorrowSurface(bw, baw, f);
      reach.MarkType(f.result);
      for (const auto& p : f.parameters) {
        reach.MarkType(p.type);
      }
      if (FnContributesInlineBody(f)) {
        reach.visited_fns.insert(&f);
        if (f.body) {
          reach.MarkStmt(*f.body);
        }
        if (f.async_function && f.async_poll && f.async_poll->body) {
          reach.MarkStmt(*f.async_poll->body);
        }
        iw.local_sym_map_.clear();
        iw.WriteString(f.name);
        iw.WriteString(f.inline_hint);
        iw.WriteBool(f.const_fn);
        iaw.WriteGenericParams(f.generics);
        iaw.WriteOptStmt(f.body.get());
        if (f.async_function && f.async_poll && f.async_poll->body) {
          iaw.WriteOptStmt(f.async_poll->body.get());
        }
      }
    }

    // 5. Exported constants, aliases, statics
    for (const auto& c : m.constants) {
      if (!IsPkgExportedName(m, c.public_symbol, c.name)) {
        continue;
      }
      reach.visited_consts.insert(&c);
      reach.MarkType(c.type);
      if (c.expr) {
        reach.MarkExpr(*c.expr);
      }
      dw.WriteString(c.name);
      dw.WriteString(c.link_name);
      daw.WriteType(c.type);
      iw.local_sym_map_.clear();
      iw.WriteString(c.name);
      iaw.WriteOptExpr(c.expr.get());
    }
    for (const auto& al : m.aliases) {
      if (!IsPkgExportedName(m, al.public_symbol, al.name)) {
        continue;
      }
      reach.MarkType(al.target);
      if (al.resolved) {
        reach.MarkType(*al.resolved);
      }
      dw.WriteString(al.name);
      daw.WriteType(al.target);
      daw.WriteGenericParams(al.generics);
      daw.WriteOptType(al.resolved);
    }
    for (const auto& g : m.globals) {
      if (g.is_static && IsPkgExportedName(m, g.public_symbol, g.name)) {
        reach.MarkType(g.type);
        dw.WriteString(g.name);
        dw.WriteString(g.link_name);
        daw.WriteType(g.type);
        dw.WriteBool(g.mutable_binding);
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
    WriteStructLayoutSurface(lw, law, program, *s);
    bw.WriteString(s->module_name);
    bw.WriteString(s->name);
    baw.WriteCapFormulas(s->cap_formulas);
    iw.WriteString(s->module_name);
    iw.WriteString(s->name);
    iaw.WriteType(s->type);
    iaw.WriteGenericParams(s->generics);
    for (const auto& fld : s->fields) {
      iw.WriteString(fld.name);
      iaw.WriteType(fld.type);
    }
  }
  std::sort(reach.extra_private_enums.begin(), reach.extra_private_enums.end(),
            [](const Enumeration* a, const Enumeration* b) {
              return std::tie(a->module_name, a->name) <
                     std::tie(b->module_name, b->name);
            });
  for (const Enumeration* e : reach.extra_private_enums) {
    WriteEnumLayoutSurface(lw, law, program, *e);
    bw.WriteString(e->module_name);
    bw.WriteString(e->name);
    baw.WriteCapFormulas(e->cap_formulas);
    iw.WriteString(e->module_name);
    iw.WriteString(e->name);
    iaw.WriteType(e->type);
    iaw.WriteGenericParams(e->generics);
  }
  std::sort(reach.extra_private_fns.begin(), reach.extra_private_fns.end(),
            [](const Function* a, const Function* b) {
              return std::tie(a->link_name, a->name) <
                     std::tie(b->link_name, b->name);
            });
  for (const Function* f : reach.extra_private_fns) {
    WriteFnDeclSignature(iw, iaw, *f);
    WriteFnBorrowSurface(bw, baw, *f);
    iw.local_sym_map_.clear();
    iaw.WriteOptStmt(f->body.get());
  }
  std::sort(reach.extra_private_consts.begin(),
            reach.extra_private_consts.end(),
            [](const Constant* a, const Constant* b) {
              return std::tie(a->link_name, a->name) <
                     std::tie(b->link_name, b->name);
            });
  for (const Constant* c : reach.extra_private_consts) {
    iw.WriteString(c->name);
    iw.WriteString(c->link_name);
    iaw.WriteType(c->type);
    iw.local_sym_map_.clear();
    iaw.WriteOptExpr(c->expr.get());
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
  dw.WriteVarUint(conf_keys.size());
  for (const auto& k : conf_keys) {
    dw.WriteString(k);
  }

  const std::string decl_bytes = dw.FinishWithStrings();
  const std::string layout_bytes = lw.FinishWithStrings();
  const std::string borrow_bytes = bw.FinishWithStrings();
  const std::string inline_bytes = iw.FinishWithStrings();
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
      if (!IsPkgExportedFn(u->module, f)) {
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
            f.link_name, std::pair{u->package_id, FnContributesInlineBody(f)});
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
            FnContributesInlineBody(*fit->second)) {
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
        ScanTypeDeps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
      }
    }
    for (const auto& e : u->module.enumerations) {
      for (const auto& v : e.variants) {
        for (const auto& fld : v.fields) {
          ScanTypeDeps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
        }
      }
    }
    for (const auto& f : u->module.functions) {
      for (const auto& p : f.parameters) {
        ScanTypeDeps(p.type, nominal_to_pkg, package_id, dep_masks, true);
      }
      ScanTypeDeps(f.result, nominal_to_pkg, package_id, dep_masks, true);
      if (f.body) {
        ScanStmtDeps(*f.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     package_id, dep_masks);
      }
    }
    for (const auto& sm : u->module.synthesized_methods) {
      if (!sm) {
        continue;
      }
      for (const auto& p : sm->parameters) {
        ScanTypeDeps(p.type, nominal_to_pkg, package_id, dep_masks, true);
      }
      ScanTypeDeps(sm->result, nominal_to_pkg, package_id, dep_masks, true);
      if (sm->body) {
        ScanStmtDeps(*sm->body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     package_id, dep_masks);
      }
    }
    for (const auto& iface : u->module.interfaces) {
      for (const auto& req : iface.requirements) {
        for (const auto& p : req.parameters) {
          ScanTypeDeps(p.type, nominal_to_pkg, package_id, dep_masks, true);
        }
        ScanTypeDeps(req.result, nominal_to_pkg, package_id, dep_masks, true);
        if (req.body) {
          ScanStmtDeps(*req.body, mod_to_pkg, nominal_to_pkg,
                       link_to_pkg_inline, package_id, dep_masks);
        }
      }
      for (const auto& at : iface.types) {
        if (at.type) {
          ScanTypeDeps(*at.type, nominal_to_pkg, package_id, dep_masks, true);
        }
        if (at.resolved) {
          ScanTypeDeps(*at.resolved, nominal_to_pkg, package_id, dep_masks,
                       true);
        }
      }
      for (const auto& ac : iface.constants) {
        ScanTypeDeps(ac.type, nominal_to_pkg, package_id, dep_masks, true);
        if (ac.resolved) {
          ScanTypeDeps(*ac.resolved, nominal_to_pkg, package_id, dep_masks,
                       true);
        }
      }
    }
    for (const auto& c : u->module.constants) {
      ScanTypeDeps(c.type, nominal_to_pkg, package_id, dep_masks, true);
      if (c.expr) {
        ScanAstDeps(*c.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    package_id, dep_masks);
      }
    }
    for (const auto& al : u->module.aliases) {
      ScanTypeDeps(al.target, nominal_to_pkg, package_id, dep_masks, true);
      if (al.resolved) {
        ScanTypeDeps(*al.resolved, nominal_to_pkg, package_id, dep_masks, true);
      }
    }
    for (const auto& g : u->module.globals) {
      if (g.annotation) {
        ScanTypeDeps(*g.annotation, nominal_to_pkg, package_id, dep_masks,
                     true);
      }
      ScanTypeDeps(g.type, nominal_to_pkg, package_id, dep_masks, true);
      if (g.initializer) {
        ScanAstDeps(*g.initializer, mod_to_pkg, nominal_to_pkg,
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
