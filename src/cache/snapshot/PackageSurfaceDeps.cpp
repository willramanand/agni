#include "cache/snapshot/PackageSurfaceInternal.hpp"
#include "cache/snapshot/PackageSurface.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/SurfaceDependencies.hpp"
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
  if (!t.m_Name.Empty()) {
    if (const auto it = nominal_to_pkg.find(t.m_Name.Str());
        it != nominal_to_pkg.end()) {
      uint8_t bits = SurfaceFacetMask(SurfaceFacet::Decl);
      if (by_value) {
        bits |= SurfaceFacetMask(SurfaceFacet::Layout);
      }
      if (t.m_Traits && t.m_Traits->m_Parametric) {
        bits |= SurfaceFacetMask(SurfaceFacet::Inline);
      }
      note_pkg(it->second, bits);
    }
  }
  const bool elem_by_value =
      by_value && !t.Reference() && t.m_Form != Type::Form::Pointer;
  if (t.m_Element) {
    ScanTypeDeps(*t.m_Element, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.m_Error) {
    ScanTypeDeps(*t.m_Error, nominal_to_pkg, self_pkg, masks, elem_by_value);
  }
  if (t.m_Args) {
    for (const auto& a : *t.m_Args) {
      ScanTypeDeps(a.m_Type, nominal_to_pkg, self_pkg, masks, true);
    }
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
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
  if (s.m_Annotation) {
    ScanTypeDeps(*s.m_Annotation, nominal_to_pkg, self_pkg, masks, true);
  }
  ScanTypeDeps(s.m_Type, nominal_to_pkg, self_pkg, masks, true);
  if (s.m_Expr) {
    ScanAstDeps(*s.m_Expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  if (s.m_Condition) {
    ScanAstDeps(*s.m_Condition, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  if (s.m_Place) {
    ScanAstDeps(*s.m_Place, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  for (const auto& st : s.m_Statements) {
    if (st) {
      ScanStmtDeps(*st, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                   self_pkg, masks);
    }
  }
  if (s.m_Body) {
    ScanStmtDeps(*s.m_Body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.m_Otherwise) {
    ScanStmtDeps(*s.m_Otherwise, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.m_Init) {
    ScanStmtDeps(*s.m_Init, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                 self_pkg, masks);
  }
  if (s.m_Increment) {
    ScanStmtDeps(*s.m_Increment, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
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
  ScanTypeDeps(e.m_Type, nominal_to_pkg, self_pkg, masks,
               e.m_IsPlace || e.m_LayoutQuery);
  if (e.m_CastType.Present()) {
    ScanTypeDeps(e.m_CastType.Get(), nominal_to_pkg, self_pkg, masks, true);
  }
  if (e.m_TypeArgs) {
    for (const auto& ta : *e.m_TypeArgs) {
      ScanTypeDeps(ta.m_Type, nominal_to_pkg, self_pkg, masks, true);
    }
  }
  if (e.m_LayoutQuery && !e.m_Type.m_Name.Empty()) {
    if (const auto it = nominal_to_pkg.find(e.m_Type.m_Name.Str());
        it != nominal_to_pkg.end() && it->second != self_pkg) {
      masks[it->second] |= SurfaceFacetMask(SurfaceFacet::Layout);
    }
  }
  if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) {
    if (!e.m_LinkName.Empty()) {
      if (const auto lit = link_to_pkg_inline.find(e.m_LinkName);
          lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
        uint8_t bits = SurfaceFacetMask(SurfaceFacet::Decl) |
                       SurfaceFacetMask(SurfaceFacet::BorrowExport);
        if (lit->second.second) {
          bits |= SurfaceFacetMask(SurfaceFacet::Inline);
        }
        masks[lit->second.first] |= bits;
      }
    }
    if (!e.m_Type.m_Name.Empty()) {
      if (const auto it = nominal_to_pkg.find(e.m_Type.m_Name.Str());
          it != nominal_to_pkg.end() && it->second != self_pkg) {
        masks[it->second] |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
      }
    }
    if (e.m_InstanceCall && e.m_InstanceCall->m_Generic &&
        !e.m_InstanceCall->m_Generic->m_LinkName.empty()) {
      if (const auto lit =
              link_to_pkg_inline.find(e.m_InstanceCall->m_Generic->m_LinkName);
          lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
        masks[lit->second.first] |=
            SurfaceFacetMask(SurfaceFacet::Decl) |
            SurfaceFacetMask(SurfaceFacet::BorrowExport) |
            SurfaceFacetMask(SurfaceFacet::Inline);
      }
    }
    if (e.m_BoundInterface && !e.m_BoundInterface->m_ModuleName.empty()) {
      if (const auto mit = mod_to_pkg.find(e.m_BoundInterface->m_ModuleName);
          mit != mod_to_pkg.end() && mit->second != self_pkg) {
        masks[mit->second] |= SurfaceFacetMask(SurfaceFacet::Decl) |
                              SurfaceFacetMask(SurfaceFacet::BorrowExport);
      }
    }
    if (e.m_DynInterface && !e.m_DynInterface->m_ModuleName.empty()) {
      if (const auto mit = mod_to_pkg.find(e.m_DynInterface->m_ModuleName);
          mit != mod_to_pkg.end() && mit->second != self_pkg) {
        masks[mit->second] |= SurfaceFacetMask(SurfaceFacet::Decl) |
                              SurfaceFacetMask(SurfaceFacet::BorrowExport);
      }
    }
  }
  for (const auto& a : e.m_Args) {
    if (a) {
      ScanAstDeps(*a, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                  masks);
    }
  }
  if (e.m_Count) {
    ScanAstDeps(*e.m_Count, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                self_pkg, masks);
  }
  for (const auto& arm : e.m_Arms) {
    if (!arm) {
      continue;
    }
    for (const auto& t : arm->m_Types) {
      ScanTypeDeps(t, nominal_to_pkg, self_pkg, masks, true);
    }
    for (const auto& vp : arm->m_Values) {
      if (vp.m_Low) {
        ScanAstDeps(*vp.m_Low, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
      }
      if (vp.m_High) {
        ScanAstDeps(*vp.m_High, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    self_pkg, masks);
      }
    }
    if (arm->m_Guard) {
      ScanAstDeps(*arm->m_Guard, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
    }
    if (arm->m_Expr) {
      ScanAstDeps(*arm->m_Expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                  self_pkg, masks);
    }
    if (arm->m_Body) {
      ScanStmtDeps(*arm->m_Body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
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
  for (const auto& u : program.m_Units) {
    if (!u || u->m_ShippedStd || u->m_PackageId.empty()) {
      continue;
    }
    mod_to_pkg.emplace(u->m_Module.m_Name, u->m_PackageId);
    mod_by_name.emplace(u->m_Module.m_Name, &u->m_Module);
    for (const auto& s : u->m_Module.m_Structures) {
      if (!s.m_Type.m_Name.Empty()) {
        nominal_to_pkg.emplace(s.m_Type.m_Name.Str(), u->m_PackageId);
      }
    }
    for (const auto& e : u->m_Module.m_Enumerations) {
      if (!e.m_Type.m_Name.Empty()) {
        nominal_to_pkg.emplace(e.m_Type.m_Name.Str(), u->m_PackageId);
      }
    }
    for (const auto& f : u->m_Module.m_Functions) {
      exported_fns.emplace(u->m_Module.m_Name + "::" + f.m_Name, &f);
      if (!f.m_LinkName.empty()) {
        link_to_pkg_inline.emplace(
            f.m_LinkName, std::pair{u->m_PackageId, FnContributesInlineBody(f)});
      }
    }
  }

  std::unordered_map<std::string, uint8_t> dep_masks;
  for (const auto& u : program.m_Units) {
    if (!u || u->m_ShippedStd || u->m_PackageId != package_id) {
      continue;
    }
    for (const auto& [_, dep_idx] : u->m_Imports) {
      if (dep_idx < program.m_Units.size()) {
        const auto& du = *program.m_Units[dep_idx];
        if (!du.m_ShippedStd && !du.m_PackageId.empty() &&
            du.m_PackageId != package_id) {
          dep_masks[du.m_PackageId] |= SurfaceFacetMask(SurfaceFacet::Decl);
        }
      }
    }
    for (const auto& [_, sym] : u->m_ImportedSymbols) {
      if (sym.m_Unit >= program.m_Units.size()) {
        continue;
      }
      const auto& du = *program.m_Units[sym.m_Unit];
      if (du.m_ShippedStd || du.m_PackageId.empty() ||
          du.m_PackageId == package_id) {
        continue;
      }
      uint8_t& mask = dep_masks[du.m_PackageId];
      mask |= SurfaceFacetMask(SurfaceFacet::Decl);
      if (sym.m_Kind == Unit::ImportedSymbol::Kind::Function) {
        mask |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
        if (const auto fit =
                exported_fns.find(du.m_Module.m_Name + "::" + sym.m_Name);
            fit != exported_fns.end() &&
            FnContributesInlineBody(*fit->second)) {
          mask |= SurfaceFacetMask(SurfaceFacet::Inline);
        }
      } else if (sym.m_Kind == Unit::ImportedSymbol::Kind::Constant) {
        mask |= SurfaceFacetMask(SurfaceFacet::Inline);
      } else if (sym.m_Kind == Unit::ImportedSymbol::Kind::Structure) {
        for (const auto& st : du.m_Module.m_Structures) {
          if (st.m_Name == sym.m_Name && !st.m_Generics.empty()) {
            mask |= SurfaceFacetMask(SurfaceFacet::Inline);
          }
        }
      } else if (sym.m_Kind == Unit::ImportedSymbol::Kind::Enumeration) {
        for (const auto& en : du.m_Module.m_Enumerations) {
          if (en.m_Name == sym.m_Name && !en.m_Generics.empty()) {
            mask |= SurfaceFacetMask(SurfaceFacet::Inline);
          }
        }
      }
    }
    for (const auto& s : u->m_Module.m_Structures) {
      for (const auto& fld : s.m_Fields) {
        ScanTypeDeps(fld.m_Type, nominal_to_pkg, package_id, dep_masks, true);
      }
    }
    for (const auto& e : u->m_Module.m_Enumerations) {
      for (const auto& v : e.m_Variants) {
        for (const auto& fld : v.m_Fields) {
          ScanTypeDeps(fld.m_Type, nominal_to_pkg, package_id, dep_masks, true);
        }
      }
    }
    for (const auto& f : u->m_Module.m_Functions) {
      for (const auto& p : f.m_Parameters) {
        ScanTypeDeps(p.m_Type, nominal_to_pkg, package_id, dep_masks, true);
      }
      ScanTypeDeps(f.m_Result, nominal_to_pkg, package_id, dep_masks, true);
      if (f.m_Body) {
        ScanStmtDeps(*f.m_Body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     package_id, dep_masks);
      }
    }
    for (const auto& sm : u->m_Module.m_SynthesizedMethods) {
      if (!sm) {
        continue;
      }
      for (const auto& p : sm->m_Parameters) {
        ScanTypeDeps(p.m_Type, nominal_to_pkg, package_id, dep_masks, true);
      }
      ScanTypeDeps(sm->m_Result, nominal_to_pkg, package_id, dep_masks, true);
      if (sm->m_Body) {
        ScanStmtDeps(*sm->m_Body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                     package_id, dep_masks);
      }
    }
    for (const auto& iface : u->m_Module.m_Interfaces) {
      for (const auto& req : iface.m_Requirements) {
        for (const auto& p : req.m_Parameters) {
          ScanTypeDeps(p.m_Type, nominal_to_pkg, package_id, dep_masks, true);
        }
        ScanTypeDeps(req.m_Result, nominal_to_pkg, package_id, dep_masks, true);
        if (req.m_Body) {
          ScanStmtDeps(*req.m_Body, mod_to_pkg, nominal_to_pkg,
                       link_to_pkg_inline, package_id, dep_masks);
        }
      }
      for (const auto& at : iface.m_Types) {
        if (at.m_Type) {
          ScanTypeDeps(*at.m_Type, nominal_to_pkg, package_id, dep_masks, true);
        }
        if (at.m_Resolved) {
          ScanTypeDeps(*at.m_Resolved, nominal_to_pkg, package_id, dep_masks,
                       true);
        }
      }
      for (const auto& ac : iface.m_Constants) {
        ScanTypeDeps(ac.m_Type, nominal_to_pkg, package_id, dep_masks, true);
        if (ac.m_Resolved) {
          ScanTypeDeps(*ac.m_Resolved, nominal_to_pkg, package_id, dep_masks,
                       true);
        }
      }
    }
    for (const auto& c : u->m_Module.m_Constants) {
      ScanTypeDeps(c.m_Type, nominal_to_pkg, package_id, dep_masks, true);
      if (c.m_Expr) {
        ScanAstDeps(*c.m_Expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                    package_id, dep_masks);
      }
    }
    for (const auto& al : u->m_Module.m_Aliases) {
      ScanTypeDeps(al.m_Target, nominal_to_pkg, package_id, dep_masks, true);
      if (al.m_Resolved) {
        ScanTypeDeps(*al.m_Resolved, nominal_to_pkg, package_id, dep_masks, true);
      }
    }
    for (const auto& g : u->m_Module.m_Globals) {
      if (g.m_Annotation) {
        ScanTypeDeps(*g.m_Annotation, nominal_to_pkg, package_id, dep_masks,
                     true);
      }
      ScanTypeDeps(g.m_Type, nominal_to_pkg, package_id, dep_masks, true);
      if (g.m_Initializer) {
        ScanAstDeps(*g.m_Initializer, mod_to_pkg, nominal_to_pkg,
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
    dep.consumed_mask = mask ? mask : SurfaceFacetMask(SurfaceFacet::Decl);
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
