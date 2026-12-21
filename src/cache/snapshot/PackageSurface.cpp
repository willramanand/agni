#include "cache/snapshot/PackageSurface.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/PackageSurfaceInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"

namespace Agni {

using snapshot_internal::AstWriter;
using snapshot_internal::BinWriter;
using snapshot_internal::FnContributesInlineBody;
using snapshot_internal::IsPkgExportedFn;
using snapshot_internal::IsPkgExportedName;
using snapshot_internal::PkgReachState;
using snapshot_internal::PtrLookup;
using snapshot_internal::WriteEnumLayoutSurface;
using snapshot_internal::WriteFnBorrowSurface;
using snapshot_internal::WriteFnDeclSignature;
using snapshot_internal::WriteStructLayoutSurface;

SplitSurfaceHash ComputePackageSplitSurface(const Program& program,
                                            std::string_view package_id) {
  std::unordered_set<size_t> owned_set;
  std::vector<size_t> owned_indices;
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    const auto& u = *program.m_Units[i];
    if (!u.m_ShippedStd && u.m_PackageId == package_id) {
      owned_set.insert(i);
      owned_indices.push_back(i);
    }
  }
  std::sort(
      owned_indices.begin(), owned_indices.end(), [&](size_t a, size_t b) {
        return program.m_Units[a]->m_Module.m_Name < program.m_Units[b]->m_Module.m_Name;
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
    const auto& u = *program.m_Units[idx];
    for (const auto& s : u.m_Module.m_Structures) {
      if (!s.m_Type.m_Name.Empty()) {
        reach.structs_by_name.emplace(s.m_Type.m_Name.Str(),
                                      std::pair{&s, &u.m_Module});
      }
    }
    for (const auto& e : u.m_Module.m_Enumerations) {
      if (!e.m_Type.m_Name.Empty()) {
        reach.enums_by_name.emplace(e.m_Type.m_Name.Str(),
                                    std::pair{&e, &u.m_Module});
      }
    }
    for (const auto& f : u.m_Module.m_Functions) {
      reach.owned_fn_modules.emplace(&f, &u.m_Module);
      if (!f.m_LinkName.empty()) {
        reach.fns_by_link.emplace(f.m_LinkName, std::pair{&f, &u.m_Module});
      }
    }
    for (const auto& c : u.m_Module.m_Constants) {
      if (!c.m_LinkName.empty()) {
        reach.consts_by_link.emplace(c.m_LinkName, std::pair{&c, &u.m_Module});
      }
      if (c.m_Name.starts_with("$default$")) {
        pkg_default_consts.emplace(u.m_Module.m_Name + "::" + c.m_Name, &c);
      }
    }
  }

  for (const size_t idx : owned_indices) {
    const auto& u = *program.m_Units[idx];
    const auto& m = u.m_Module;
    dw.WriteString(m.m_Name);

    std::vector<const Import*> pub_imports;
    for (const auto& imp : m.m_Imports) {
      if (imp.m_PublicSymbol) {
        pub_imports.push_back(&imp);
      }
    }
    dw.WriteVarUint(pub_imports.size());
    for (const Import* imp : pub_imports) {
      dw.WriteString(imp->m_Path);
      dw.WriteString(imp->m_Alias);
      daw.WriteTargetPreds(imp->m_TargetConditions);
    }

    // 1. Structures (plus field defaults `$default$...`!)
    for (const auto& s : m.m_Structures) {
      if (!IsPkgExportedName(m, s.m_PublicSymbol, s.m_Name)) {
        continue;
      }
      reach.MarkStruct(&s, &m);
      dw.WriteString(s.m_Name);
      dw.WriteString(s.m_ModuleName);
      daw.WriteType(s.m_Type);
      daw.WriteGenericParams(s.m_Generics);
      bool has_private_fields = false;
      for (const auto& fld : s.m_Fields) {
        if (fld.m_PublicSymbol && !fld.m_PackageOnly) {
          dw.WriteBool(true);
          dw.WriteString(fld.m_Name);
          daw.WriteType(fld.m_Type);
          dw.WriteBool(fld.m_HasDefault);
          daw.WriteBuiltinAnns(fld.m_Annotations);
          daw.WriteUserAnns(fld.m_UserAnnotations);
          if (fld.m_HasDefault) {
            const auto dkey =
                m.m_Name + "::" + DefaultConstantName(s.m_Name, fld.m_Name);
            if (const auto cit = pkg_default_consts.find(dkey);
                cit != pkg_default_consts.end() && cit->second) {
              dw.WriteBool(true);
              daw.WriteType(cit->second->m_Type);
              dw.normalize_locals_ = true;
              dw.local_sym_map_.clear();
              daw.WriteOptExpr(cit->second->m_Expr.Get());
              dw.local_sym_map_.clear();
              dw.normalize_locals_ = false;
              iw.local_sym_map_.clear();
              iaw.WriteOptExpr(cit->second->m_Expr.Get());
              if (cit->second->m_Expr) {
                reach.MarkExpr(*cit->second->m_Expr);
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
      dw.WriteBool(s.m_CLayout);
      dw.WriteBool(s.m_CUnion);
      dw.WriteBool(s.m_RefStruct);
      dw.WriteBool(s.m_Linear);
      dw.WriteBool(s.m_Distinct);
      dw.WriteBool(s.m_CEnum);
      dw.WriteBool(s.m_COpaque);
      daw.WriteBuiltinAnns(s.m_Annotations);
      daw.WriteUserAnns(s.m_UserAnnotations);

      WriteStructLayoutSurface(lw, law, program, s);

      bw.WriteString(s.m_Name);
      uint16_t sb = 0;
      if (s.m_Linear) {
        sb |= (1u << 0);
      }
      if (s.m_UnsafeShare) {
        sb |= (1u << 1);
      }
      if (s.m_UnsafeTransfer) {
        sb |= (1u << 2);
      }
      if (s.m_UnsafeReloadSafe) {
        sb |= (1u << 3);
      }
      if (s.m_NotShare) {
        sb |= (1u << 4);
      }
      if (s.m_NotTransfer) {
        sb |= (1u << 5);
      }
      if (s.m_NotReloadSafe) {
        sb |= (1u << 6);
      }
      if (s.m_NotCopy) {
        sb |= (1u << 7);
      }
      if (s.m_PromisedCopy) {
        sb |= (1u << 8);
      }
      if (s.m_PromisedPlain) {
        sb |= (1u << 9);
      }
      bw.WriteU16(sb);
      baw.WriteFnRef(s.m_Destructor);
      baw.WriteCapFormulas(s.m_CapFormulas);
    }

    // 2. Enumerations
    for (const auto& e : m.m_Enumerations) {
      if (!IsPkgExportedName(m, e.m_PublicSymbol, e.m_Name)) {
        continue;
      }
      reach.MarkEnum(&e, &m);
      dw.WriteString(e.m_Name);
      dw.WriteString(e.m_ModuleName);
      daw.WriteType(e.m_Type);
      daw.WriteOptType(e.m_ReprType);
      daw.WriteGenericParams(e.m_Generics);
      dw.WriteBool(e.m_RefEnum);
      dw.WriteBool(e.m_Linear);
      dw.WriteVarUint(e.m_Variants.size());
      for (const auto& v : e.m_Variants) {
        dw.WriteString(v.m_Name);
        dw.WriteBool(v.m_Wraps);
        dw.WriteBool(v.m_Inactive);
        dw.WriteBool(v.m_HasDiscriminant);
        dw.WriteWide(v.m_DiscriminantValue);
        dw.WriteVarUint(v.m_Fields.size());
        for (const auto& f : v.m_Fields) {
          dw.WriteString(f.m_Name);
          daw.WriteType(f.m_Type);
        }
        daw.WriteUserAnns(v.m_UserAnnotations);
      }
      daw.WriteBuiltinAnns(e.m_Annotations);
      daw.WriteUserAnns(e.m_UserAnnotations);

      WriteEnumLayoutSurface(lw, law, program, e);

      bw.WriteString(e.m_Name);
      uint16_t eb = 0;
      if (e.m_Linear) {
        eb |= (1u << 0);
      }
      if (e.m_UnsafeShare) {
        eb |= (1u << 1);
      }
      if (e.m_UnsafeTransfer) {
        eb |= (1u << 2);
      }
      if (e.m_UnsafeReloadSafe) {
        eb |= (1u << 3);
      }
      if (e.m_NotShare) {
        eb |= (1u << 4);
      }
      if (e.m_NotTransfer) {
        eb |= (1u << 5);
      }
      if (e.m_NotReloadSafe) {
        eb |= (1u << 6);
      }
      if (e.m_NotCopy) {
        eb |= (1u << 7);
      }
      if (e.m_PromisedCopy) {
        eb |= (1u << 8);
      }
      if (e.m_PromisedPlain) {
        eb |= (1u << 9);
      }
      bw.WriteU16(eb);
      baw.WriteFnRef(e.m_Destructor);
      baw.WriteCapFormulas(e.m_CapFormulas);
    }

    // 3. Interfaces
    for (const auto& iface : m.m_Interfaces) {
      if (!IsPkgExportedName(m, iface.m_PublicSymbol, iface.m_Name)) {
        continue;
      }
      dw.WriteString(iface.m_Name);
      dw.WriteString(iface.m_ModuleName);
      dw.WriteBool(iface.m_UnsafeInterface);
      daw.WriteGenericParams(iface.m_Generics);
      daw.WriteBuiltinAnns(iface.m_Annotations);
      dw.WriteVarUint(iface.m_Requirements.size());
      for (const auto& req : iface.m_Requirements) {
        WriteFnDeclSignature(dw, daw, req);
        WriteFnBorrowSurface(bw, baw, req);
        reach.MarkType(req.m_Result);
        for (const auto& p : req.m_Parameters) {
          reach.MarkType(p.m_Type);
        }
        if (req.m_HasDefaultBody && req.m_Body) {
          reach.MarkStmt(*req.m_Body);
          dw.normalize_locals_ = true;
          dw.local_sym_map_.clear();
          daw.WriteOptStmt(req.m_Body.Get());
          dw.local_sym_map_.clear();
          dw.normalize_locals_ = false;
          iw.local_sym_map_.clear();
          iw.WriteString(iface.m_Name);
          iw.WriteString(req.m_Name);
          iaw.WriteOptStmt(req.m_Body.Get());
        }
      }
      dw.WriteVarUint(iface.m_Types.size());
      for (const auto& at : iface.m_Types) {
        dw.WriteString(at.m_Name);
        daw.WriteOptType(at.m_Type);
        dw.WriteBool(at.m_Ref);
        daw.WriteGenericParams(at.m_Bound);
      }
      dw.WriteVarUint(iface.m_Constants.size());
      for (const auto& ac : iface.m_Constants) {
        dw.WriteString(ac.m_Name);
        daw.WriteType(ac.m_Type);
      }
    }

    // 4. Functions (exported signatures vs borrow contract vs
    // inline/generic/const bodies)
    for (const auto& f : m.m_Functions) {
      if (!IsPkgExportedFn(m, f)) {
        continue;
      }
      WriteFnDeclSignature(dw, daw, f);
      WriteFnBorrowSurface(bw, baw, f);
      reach.MarkType(f.m_Result);
      for (const auto& p : f.m_Parameters) {
        reach.MarkType(p.m_Type);
      }
      if (FnContributesInlineBody(f)) {
        reach.visited_fns.insert(&f);
        if (f.m_Body) {
          reach.MarkStmt(*f.m_Body);
        }
        if (f.m_AsyncFunction && f.m_AsyncPoll && f.m_AsyncPoll->m_Body) {
          reach.MarkStmt(*f.m_AsyncPoll->m_Body);
        }
        iw.local_sym_map_.clear();
        iw.WriteString(f.m_Name);
        iw.WriteString(f.m_InlineHint);
        iw.WriteBool(f.m_ConstFn);
        iaw.WriteGenericParams(f.m_Generics);
        iaw.WriteOptStmt(f.m_Body.Get());
        if (f.m_AsyncFunction && f.m_AsyncPoll && f.m_AsyncPoll->m_Body) {
          iaw.WriteOptStmt(f.m_AsyncPoll->m_Body.Get());
        }
      }
    }

    // 5. Exported constants, aliases, statics
    for (const auto& c : m.m_Constants) {
      if (!IsPkgExportedName(m, c.m_PublicSymbol, c.m_Name)) {
        continue;
      }
      reach.visited_consts.insert(&c);
      reach.MarkType(c.m_Type);
      if (c.m_Expr) {
        reach.MarkExpr(*c.m_Expr);
      }
      dw.WriteString(c.m_Name);
      dw.WriteString(c.m_LinkName);
      daw.WriteType(c.m_Type);
      iw.local_sym_map_.clear();
      iw.WriteString(c.m_Name);
      iaw.WriteOptExpr(c.m_Expr.Get());
    }
    for (const auto& al : m.m_Aliases) {
      if (!IsPkgExportedName(m, al.m_PublicSymbol, al.m_Name)) {
        continue;
      }
      reach.MarkType(al.m_Target);
      if (al.m_Resolved) {
        reach.MarkType(*al.m_Resolved);
      }
      dw.WriteString(al.m_Name);
      daw.WriteType(al.m_Target);
      daw.WriteGenericParams(al.m_Generics);
      daw.WriteOptType(al.m_Resolved);
    }
    for (const auto& g : m.m_Globals) {
      if (g.m_IsStatic && IsPkgExportedName(m, g.m_PublicSymbol, g.m_Name)) {
        reach.MarkType(g.m_Type);
        dw.WriteString(g.m_Name);
        dw.WriteString(g.m_LinkName);
        daw.WriteType(g.m_Type);
        dw.WriteBool(g.m_MutableBinding);
      }
    }
  }

  // Hash private types & private helpers reachable from exported
  // generics/inlines/constants.
  std::sort(reach.extra_private_structs.begin(),
            reach.extra_private_structs.end(),
            [](const Structure* a, const Structure* b) {
              return std::tie(a->m_ModuleName, a->m_Name) <
                     std::tie(b->m_ModuleName, b->m_Name);
            });
  for (const Structure* s : reach.extra_private_structs) {
    WriteStructLayoutSurface(lw, law, program, *s);
    bw.WriteString(s->m_ModuleName);
    bw.WriteString(s->m_Name);
    baw.WriteCapFormulas(s->m_CapFormulas);
    iw.WriteString(s->m_ModuleName);
    iw.WriteString(s->m_Name);
    iaw.WriteType(s->m_Type);
    iaw.WriteGenericParams(s->m_Generics);
    for (const auto& fld : s->m_Fields) {
      iw.WriteString(fld.m_Name);
      iaw.WriteType(fld.m_Type);
    }
  }
  std::sort(reach.extra_private_enums.begin(), reach.extra_private_enums.end(),
            [](const Enumeration* a, const Enumeration* b) {
              return std::tie(a->m_ModuleName, a->m_Name) <
                     std::tie(b->m_ModuleName, b->m_Name);
            });
  for (const Enumeration* e : reach.extra_private_enums) {
    WriteEnumLayoutSurface(lw, law, program, *e);
    bw.WriteString(e->m_ModuleName);
    bw.WriteString(e->m_Name);
    baw.WriteCapFormulas(e->m_CapFormulas);
    iw.WriteString(e->m_ModuleName);
    iw.WriteString(e->m_Name);
    iaw.WriteType(e->m_Type);
    iaw.WriteGenericParams(e->m_Generics);
  }
  std::sort(reach.extra_private_fns.begin(), reach.extra_private_fns.end(),
            [](const Function* a, const Function* b) {
              return std::tie(a->m_LinkName, a->m_Name) <
                     std::tie(b->m_LinkName, b->m_Name);
            });
  for (const Function* f : reach.extra_private_fns) {
    WriteFnDeclSignature(iw, iaw, *f);
    WriteFnBorrowSurface(bw, baw, *f);
    iw.local_sym_map_.clear();
    iaw.WriteOptStmt(f->m_Body.Get());
  }
  std::sort(reach.extra_private_consts.begin(),
            reach.extra_private_consts.end(),
            [](const Constant* a, const Constant* b) {
              return std::tie(a->m_LinkName, a->m_Name) <
                     std::tie(b->m_LinkName, b->m_Name);
            });
  for (const Constant* c : reach.extra_private_consts) {
    iw.WriteString(c->m_Name);
    iw.WriteString(c->m_LinkName);
    iaw.WriteType(c->m_Type);
    iw.local_sym_map_.clear();
    iaw.WriteOptExpr(c->m_Expr.Get());
  }

  // Include package-owned conformances in decl digest cleanly (sorted by key
  // string).
  std::vector<std::string> conf_keys;
  for (const auto& [k, home] : program.m_ConformanceHomes) {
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
          iface ? std::string_view(iface->m_Name) : std::string_view();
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
  return ComputeSplitSurfaceHash(decl_bytes, layout_bytes, borrow_bytes,
                                    inline_bytes);
}

bool PackageHasReplaceBit(const Program& program, std::string_view package_id) {
  for (const auto& u : program.m_Units) {
    if (!u || u->m_ShippedStd || u->m_PackageId != package_id) {
      continue;
    }
    for (const auto& f : u->m_Module.m_Functions) {
      if (!IsPkgExportedFn(u->m_Module, f)) {
        continue;
      }
      if (std::ranges::any_of(f.m_ReplacesParameters,
                              [](bool b) { return b; })) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace Agni
