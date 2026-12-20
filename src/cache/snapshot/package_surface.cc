#include "cache/snapshot/package_surface.h"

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
#include "cache/snapshot/binary.h"
#include "cache/snapshot/model_writer.h"
#include "cache/snapshot/pointer_lookup.h"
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

bool PackageHasReplaceBit(const Program& program, std::string_view package_id) {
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

}  // namespace Agni
