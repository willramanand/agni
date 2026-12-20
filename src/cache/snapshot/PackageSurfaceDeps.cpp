#include "cache/snapshot/PackageSurfaceInternal.hpp"
#include "cache/snapshot/package_surface.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/surface_dependencies.h"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni {

using snapshot_internal::FnContributesInlineBody;

namespace {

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
    if (!e.link_name.Empty()) {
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

}  // namespace

std::optional<std::vector<PackageSnapshotDep>> ComputePackageSnapshotDeps(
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

}  // namespace Agni
