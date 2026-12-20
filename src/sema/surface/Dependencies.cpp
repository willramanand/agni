#include "sema/surface/Dependencies.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/Reflection.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

std::expected<std::string, std::string> ImportedSymbolIdentities(
    const Program& program, size_t unit, bool reexported_only) {
  if (unit >= program.m_Units.size()) {
    return std::unexpected(
        "imported_symbol_identities: unit index out of range");
  }
  std::string text;
  for (const auto& [alias, symbol] : program.m_Units[unit]->m_ImportedSymbols) {
    if (reexported_only && !symbol.m_Reexported) {
      continue;
    }
    if (symbol.m_Unit >= program.m_Units.size()) {
      return std::unexpected(
          "imported_symbol_identities: import index out of range");
    }
    const auto& defining = *program.m_Units[symbol.m_Unit];
    text += alias + '=' + std::to_string(static_cast<int>(symbol.m_Kind)) + ':' +
            defining.m_PackageId + ':' + defining.m_Module.m_Name + ':' +
            symbol.m_Name + '\n';
  }
  return text;
}

std::expected<std::vector<size_t>, std::string> DeepImportOrder(
    const Program& program, size_t unit) {
  if (unit >= program.m_Units.size()) {
    return std::unexpected("deep_import_order: unit index out of range");
  }
  std::vector<size_t> imports;
  for (const auto& [name, index] : program.m_Units[unit]->m_Imports) {
    (void)name;
    if (index >= program.m_Units.size()) {
      return std::unexpected("deep_import_order: import index out of range");
    }
    imports.push_back(index);
  }
  // Symbol imports key on their defining unit (also through `pub import`
  // re-exports, R5.3d): a facade's other items never enter an importer's key.
  for (const auto& [name, symbol] : program.m_Units[unit]->m_ImportedSymbols) {
    (void)name;
    if (symbol.m_Unit >= program.m_Units.size()) {
      return std::unexpected("deep_import_order: import index out of range");
    }
    if (symbol.m_Unit != unit) {
      imports.push_back(symbol.m_Unit);
    }
  }
  std::sort(imports.begin(), imports.end());
  imports.erase(std::unique(imports.begin(), imports.end()), imports.end());
  const auto order = [&](size_t a, size_t b) {
    const auto& left = *program.m_Units[a];
    const auto& right = *program.m_Units[b];
    return std::tie(left.m_Module.m_Name, left.m_PackageId, left.m_Source->m_Path) <
           std::tie(right.m_Module.m_Name, right.m_PackageId, right.m_Source->m_Path);
  };
  std::sort(imports.begin(), imports.end(), order);
  return imports;
}

void RecordConsumedSurface(const Program& program, size_t importer,
                             size_t imported, uint8_t mask) {
  if (importer == imported || importer >= program.m_Units.size() ||
      imported >= program.m_Units.size() || !ValidSurfaceMask(mask)) {
    return;
  }
  if (program.m_ConsumedSurfaces.size() != program.m_Units.size()) {
    program.m_ConsumedSurfaces.resize(program.m_Units.size());
  }
  program.m_ConsumedSurfaces[importer][imported] |= mask;
}

std::expected<void, std::string> surface::CollectDependencies(
    const Program& program, ReplayedUnit replayed) {
  const size_t n = program.m_Units.size();
  if (n == 0) {
    return {};
  }
  if (program.m_ConsumedSurfaces.size() != n) {
    program.m_ConsumedSurfaces.resize(n);
  }

  std::unordered_map<std::string_view, size_t> nominal_unit;
  std::unordered_map<std::string_view, std::pair<size_t, const Function*>>
      fn_by_link;
  std::unordered_map<std::string_view, size_t> const_by_link;
  std::unordered_map<const Function*, size_t> unit_of_fn;
  std::vector<uint8_t> unit_has_inline_or_const(n, 0);
  std::vector<std::unordered_set<std::string_view>> unit_inline_const_names(n);
  for (size_t u = 0; u < n; ++u) {
    if (!program.m_Units[u]) {
      continue;
    }
    const auto& m = program.m_Units[u]->m_Module;
    for (const auto& s : m.m_Structures) {
      if (!s.m_Type.m_Name.Empty()) {
        nominal_unit.emplace(s.m_Type.m_Name.Str(), u);
      }
    }
    for (const auto& e : m.m_Enumerations) {
      if (!e.m_Type.m_Name.Empty()) {
        nominal_unit.emplace(e.m_Type.m_Name.Str(), u);
      }
    }
    for (const auto& c : m.m_Constants) {
      if (!c.m_LinkName.empty()) {
        const_by_link.emplace(c.m_LinkName, u);
      }
      if (c.m_PublicSymbol) {
        unit_has_inline_or_const[u] = 1;
        unit_inline_const_names[u].insert(c.m_Name);
      }
    }
    for (const auto& f : m.m_Functions) {
      unit_of_fn.emplace(&f, u);
      if (!f.m_LinkName.empty()) {
        fn_by_link.emplace(f.m_LinkName, std::pair{u, &f});
      }
      if (f.m_ConstFn) {
        unit_has_inline_or_const[u] = 1;
        unit_inline_const_names[u].insert(f.m_Name);
      }
    }
    for (const auto& fp : m.m_SynthesizedMethods) {
      if (fp) {
        unit_of_fn.emplace(fp.get(), u);
        if (!fp->m_LinkName.empty()) {
          fn_by_link.emplace(fp->m_LinkName, std::pair{u, fp.get()});
        }
      }
    }
  }

  const uint8_t m_decl = SurfaceFacetMask(SurfaceFacet::Decl);
  const uint8_t m_layout = SurfaceFacetMask(SurfaceFacet::Layout);
  const uint8_t m_borrow = SurfaceFacetMask(SurfaceFacet::BorrowExport);
  const uint8_t m_inline = SurfaceFacetMask(SurfaceFacet::Inline);

  auto owner_of_nominal = [&](std::string_view name, const Structure*& st_out,
                              const Enumeration*& en_out) -> size_t {
    st_out = nullptr;
    en_out = nullptr;
    if (program.m_Structures) {
      if (const auto sit = program.m_Structures->find(std::string(name));
          sit != program.m_Structures->end() && sit->second) {
        st_out =
            sit->second->m_InstanceOf ? sit->second->m_InstanceOf : sit->second;
      }
    }
    if (program.m_Enumerations) {
      if (const auto eit = program.m_Enumerations->find(std::string(name));
          eit != program.m_Enumerations->end() && eit->second) {
        en_out =
            eit->second->m_InstanceOf ? eit->second->m_InstanceOf : eit->second;
      }
    }
    if (const auto it = nominal_unit.find(name); it != nominal_unit.end()) {
      return it->second;
    }
    if (st_out && !st_out->m_Type.m_Name.Empty()) {
      if (const auto it = nominal_unit.find(st_out->m_Type.m_Name.Str());
          it != nominal_unit.end()) {
        return it->second;
      }
    }
    if (en_out && !en_out->m_Type.m_Name.Empty()) {
      if (const auto it = nominal_unit.find(en_out->m_Type.m_Name.Str());
          it != nominal_unit.end()) {
        return it->second;
      }
    }
    return SIZE_MAX;
  };

  for (size_t u = 0; u < n; ++u) {
    if (!program.m_Units[u] || program.m_Units[u]->m_ShippedStd ||
        program.m_Units[u]->m_SnapshotHydrated || replayed(program, u)) {
      continue;
    }
    auto& mask_map = program.m_ConsumedSurfaces[u];
    mask_map.clear();

    std::string dep_error;
    auto mark = [&](size_t target, uint8_t bits) -> bool {
      if (target != u && target < n && bits != 0) {
        mask_map[target] |= bits;
        if ((bits & m_inline) != 0) {
          std::vector<size_t> queue{target};
          std::vector<uint8_t> seen(n, 0);
          seen[target] = 1;
          for (size_t qi = 0; qi < queue.size(); ++qi) {
            const auto order = DeepImportOrder(program, queue[qi]);
            if (!order) {
              dep_error = order.error();
              return false;
            }
            for (const size_t dep : *order) {
              if (dep < n && dep != u && !program.m_Units[dep]->m_ShippedStd &&
                  !seen[dep]) {
                seen[dep] = 1;
                mask_map[dep] |= m_inline;
                queue.push_back(dep);
              }
            }
          }
        }
      }
      return true;
    };

    const auto unit_order = DeepImportOrder(program, u);
    if (!unit_order) {
      return std::unexpected(unit_order.error());
    }
    for (const size_t dep : *unit_order) {
      if (!mark(dep, m_decl)) {
        return std::unexpected(std::move(dep_error));
      }
    }
    // Only other units can contribute. Preserve the import index checks above.
    if (n == 1) {
      continue;
    }
    for (const auto& [sym_name, sym] : program.m_Units[u]->m_ImportedSymbols) {
      (void)sym_name;
      if (sym.m_Unit < n &&
          unit_inline_const_names[sym.m_Unit].contains(sym.m_Name)) {
        mark(sym.m_Unit, m_decl | m_inline);
      }
    }
    bool saw_folded_const = false;

    std::unordered_set<std::string> visited_layout_nominals;
    std::function<void(const Type&, bool)> mark_type = [&](const Type& t,
                                                           bool by_value) {
      if (t.m_Form == Type::Form::Array) {
        saw_folded_const = true;
      }
      if (t.m_Form == Type::Form::Named) {
        const Structure* st = nullptr;
        const Enumeration* en = nullptr;
        const size_t owner = owner_of_nominal(t.m_Name.Str(), st, en);
        if (owner != SIZE_MAX) {
          uint8_t bits = m_decl;
          if (by_value) {
            bits |= m_layout;
            if (t.ContainsBorrow() || (st && (st->m_Linear || st->m_RefStruct)) ||
                (en && (en->m_Linear || en->m_RefEnum))) {
              bits |= m_borrow;
            }
          }
          if ((st && !st->m_Generics.empty()) || (en && !en->m_Generics.empty()) ||
              (t.m_Args && !t.m_Args->empty())) {
            bits |= m_inline;
          }
          mark(owner, bits);
          if (by_value && visited_layout_nominals.insert(t.m_Name.Str()).second) {
            if (st) {
              for (const auto& f : st->m_Fields) {
                mark_type(f.m_Type, !f.m_Type.Reference() && !f.m_Type.Pointer());
              }
            } else if (en) {
              for (const auto& v : en->m_Variants) {
                for (const auto& f : v.m_Fields) {
                  mark_type(f.m_Type, !f.m_Type.Reference() && !f.m_Type.Pointer());
                }
              }
            }
          }
        }
      }
      if (t.m_Form == Type::Form::SharedReference || t.m_Form == Type::Form::MutableReference ||
          t.m_Form == Type::Form::Pointer || t.m_Form == Type::Form::ConstPointer) {
        if (t.m_Element) {
          mark_type(*t.m_Element, false);
        }
      } else {
        if (t.m_Element) {
          mark_type(*t.m_Element, by_value);
        }
        if (t.m_Error) {
          mark_type(*t.m_Error, by_value);
        }
      }
      if (t.m_Args) {
        for (const auto& a : *t.m_Args) {
          mark_type(a.m_Type, false);
        }
      }
      if (t.m_Params) {
        for (const auto& p : *t.m_Params) {
          mark_type(p, false);
        }
      }
    };

    std::function<void(const Expr&)> walk_expr;
    std::function<void(const Stmt&)> walk_stmt = [&](const Stmt& st) {
      if (st.m_Kind == Stmt::Kind::Binding) {
        mark_type(st.m_Type, !st.m_Type.Reference() && !st.m_Type.Pointer());
      }
      if (st.m_Expr) {
        walk_expr(*st.m_Expr);
      }
      if (st.m_Condition) {
        walk_expr(*st.m_Condition);
      }
      if (st.m_Place) {
        walk_expr(*st.m_Place);
      }
      if (st.m_Init) {
        walk_stmt(*st.m_Init);
      }
      if (st.m_Increment) {
        walk_stmt(*st.m_Increment);
      }
      for (const auto& child : st.m_Statements) {
        if (child) {
          walk_stmt(*child);
        }
      }
      if (st.m_Body) {
        walk_stmt(*st.m_Body);
      }
      if (st.m_Otherwise) {
        walk_stmt(*st.m_Otherwise);
      }
    };
    walk_expr = [&](const Expr& e) {
      if ((e.m_Kind != Expr::Kind::Integer && e.m_Kind != Expr::Kind::Boolean &&
           (e.m_Constant || e.m_FloatingConstant)) ||
          e.m_Kind == Expr::Kind::ArrayRepeat ||
          (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text &&
           e.m_Type.StringView() && e.m_LinkName.Empty()) ||
          (e.m_Kind == Expr::Kind::Call && e.m_Text == "static_assert") ||
          e.m_LinkName == deferred_static_assert_mark) {
        saw_folded_const = true;
      }
      if (!e.m_LinkName.Empty()) {
        if (const auto cit = const_by_link.find(e.m_LinkName);
            cit != const_by_link.end()) {
          mark(cit->second, m_decl | m_inline);
        }
      }
      const bool reads_layout =
          e.m_Kind == Expr::Kind::Initializer || e.m_Kind == Expr::Kind::Variant ||
          e.m_Kind == Expr::Kind::Match || e.m_Kind == Expr::Kind::Member ||
          e.m_Kind == Expr::Kind::New || e.m_Kind == Expr::Kind::Temporary ||
          e.m_Kind == Expr::Kind::PlaceValue || e.m_Kind == Expr::Kind::ArrayLiteral ||
          e.m_Kind == Expr::Kind::ArrayRepeat;
      mark_type(e.m_Type,
                reads_layout || (!e.m_Type.Reference() && !e.m_Type.Pointer()));
      if (e.m_Kind == Expr::Kind::Cast) {
        mark_type(e.m_CastType, true);
      }
      if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) {
        size_t callee_unit = SIZE_MAX;
        const Function* callee = nullptr;
        if (e.m_InstanceCall && e.m_InstanceCall->m_Generic) {
          callee = e.m_InstanceCall->m_Generic;
          if (const auto fit = unit_of_fn.find(callee);
              fit != unit_of_fn.end()) {
            callee_unit = fit->second;
          }
          for (const auto& ga : e.m_InstanceCall->m_Args) {
            mark_type(ga, true);
          }
        } else if (!e.m_LinkName.Empty()) {
          if (const auto lit = fn_by_link.find(e.m_LinkName);
              lit != fn_by_link.end()) {
            callee_unit = lit->second.first;
            callee = lit->second.second;
          }
        }
        if (callee && callee_unit != SIZE_MAX) {
          uint8_t bits = m_decl;
          if (callee->m_InlineHint == "inline" ||
              InlineProjection(*callee) != nullptr || callee->m_ConstFn ||
              !callee->m_Generics.empty() || callee->m_OwnerGenerics != 0 ||
              e.m_InstanceCall != nullptr) {
            bits |= m_inline;
          }
          const bool mut_or_borrow_param =
              std::ranges::any_of(callee->m_Parameters, [](const Parameter& p) {
                return p.m_Type.m_Form == Type::Form::MutableReference ||
                       (p.m_Type.Reference() && p.m_Type.m_Element &&
                        p.m_Type.m_Element->ContainsBorrow());
              });
          if (callee->m_Receiver || callee->m_ExportedReceiverView.m_Active ||
              callee->m_BorrowSource || callee->m_BorrowCarried ||
              callee->m_StoreInto || mut_or_borrow_param ||
              callee->m_Result.ContainsBorrow() ||
              std::ranges::any_of(callee->m_ReplacesParameters,
                                  [](bool b) { return b; })) {
            bits |= m_borrow;
          }
          mark(callee_unit, bits);
        }
      }
      if (e.m_Count) {
        walk_expr(*e.m_Count);
      }
      for (const auto& arg : e.m_Args) {
        if (arg) {
          walk_expr(*arg);
        }
      }
      for (const auto& arm : e.m_Arms) {
        if (arm) {
          if (arm->m_Guard) {
            walk_expr(*arm->m_Guard);
          }
          if (arm->m_Expr) {
            walk_expr(*arm->m_Expr);
          }
          if (arm->m_Body) {
            walk_stmt(*arm->m_Body);
          }
        }
      }
    };

    const auto& mod = program.m_Units[u]->m_Module;
    for (const auto& st : mod.m_Structures) {
      for (const auto& fld : st.m_Fields) {
        mark_type(fld.m_Type, !fld.m_Type.Reference() && !fld.m_Type.Pointer());
      }
    }
    for (const auto& en : mod.m_Enumerations) {
      for (const auto& v : en.m_Variants) {
        for (const auto& fld : v.m_Fields) {
          mark_type(fld.m_Type, !fld.m_Type.Reference() && !fld.m_Type.Pointer());
        }
      }
    }
    for (const auto& f : mod.m_Functions) {
      for (const auto& p : f.m_Parameters) {
        mark_type(p.m_Type, false);
      }
      mark_type(f.m_Result, false);
      if (f.m_Body) {
        walk_stmt(*f.m_Body);
      }
    }
    for (const auto& fp : mod.m_SynthesizedMethods) {
      if (fp) {
        for (const auto& p : fp->m_Parameters) {
          mark_type(p.m_Type, false);
        }
        mark_type(fp->m_Result, false);
        if (fp->m_Body) {
          walk_stmt(*fp->m_Body);
        }
      }
    }
    for (const auto& c : mod.m_Constants) {
      mark_type(c.m_Type, !c.m_Type.Reference() && !c.m_Type.Pointer());
      if (c.m_Expr) {
        // Checker::constant replaces a const fn's composite result with a
        // literal tree, erasing the callee link. Source literals and aliases
        // take the late path instead, so they need no additional inline
        // dependency here.
        if (!c.m_Late && CompositeConstant(c)) {
          saw_folded_const = true;
        }
        walk_expr(*c.m_Expr);
      }
    }
    for (const auto& g : mod.m_Globals) {
      mark_type(g.m_Type, !g.m_Type.Reference() && !g.m_Type.Pointer());
      if (g.m_Initializer) {
        walk_expr(*g.m_Initializer);
      }
    }
    if (saw_folded_const) {
      const auto order = DeepImportOrder(program, u);
      if (!order) {
        return std::unexpected(order.error());
      }
      for (const size_t dep : *order) {
        if (unit_has_inline_or_const[dep] && !mark(dep, m_inline)) {
          return std::unexpected(std::move(dep_error));
        }
      }
    }
    if (!dep_error.empty()) {
      return std::unexpected(std::move(dep_error));
    }
  }
  return {};
}

}  // namespace Agni
