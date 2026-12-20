#include "sema/surface/dependencies.h"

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
#include "sema/reflection.h"
#include "source/SourceFile.hpp"

namespace Agni {

std::expected<std::string, std::string> imported_symbol_identities(
    const Program& program, size_t unit, bool reexported_only) {
  if (unit >= program.units.size()) {
    return std::unexpected(
        "imported_symbol_identities: unit index out of range");
  }
  std::string text;
  for (const auto& [alias, symbol] : program.units[unit]->imported_symbols) {
    if (reexported_only && !symbol.reexported) {
      continue;
    }
    if (symbol.unit >= program.units.size()) {
      return std::unexpected(
          "imported_symbol_identities: import index out of range");
    }
    const auto& defining = *program.units[symbol.unit];
    text += alias + '=' + std::to_string(static_cast<int>(symbol.kind)) + ':' +
            defining.package_id + ':' + defining.module.name + ':' +
            symbol.name + '\n';
  }
  return text;
}

std::expected<std::vector<size_t>, std::string> deep_import_order(
    const Program& program, size_t unit) {
  if (unit >= program.units.size()) {
    return std::unexpected("deep_import_order: unit index out of range");
  }
  std::vector<size_t> imports;
  for (const auto& [name, index] : program.units[unit]->imports) {
    (void)name;
    if (index >= program.units.size()) {
      return std::unexpected("deep_import_order: import index out of range");
    }
    imports.push_back(index);
  }
  // Symbol imports key on their defining unit (also through `pub import`
  // re-exports, R5.3d): a facade's other items never enter an importer's key.
  for (const auto& [name, symbol] : program.units[unit]->imported_symbols) {
    (void)name;
    if (symbol.unit >= program.units.size()) {
      return std::unexpected("deep_import_order: import index out of range");
    }
    if (symbol.unit != unit) {
      imports.push_back(symbol.unit);
    }
  }
  std::sort(imports.begin(), imports.end());
  imports.erase(std::unique(imports.begin(), imports.end()), imports.end());
  const auto order = [&](size_t a, size_t b) {
    const auto& left = *program.units[a];
    const auto& right = *program.units[b];
    return std::tie(left.module.name, left.package_id, left.source->m_Path) <
           std::tie(right.module.name, right.package_id, right.source->m_Path);
  };
  std::sort(imports.begin(), imports.end(), order);
  return imports;
}

void record_consumed_surface(const Program& program, size_t importer,
                             size_t imported, uint8_t mask) {
  if (importer == imported || importer >= program.units.size() ||
      imported >= program.units.size() || !valid_surface_mask(mask)) {
    return;
  }
  if (program.consumed_surfaces.size() != program.units.size()) {
    program.consumed_surfaces.resize(program.units.size());
  }
  program.consumed_surfaces[importer][imported] |= mask;
}

std::expected<void, std::string> surface::CollectDependencies(
    const Program& program, ReplayedUnit replayed) {
  const size_t n = program.units.size();
  if (n == 0) {
    return {};
  }
  if (program.consumed_surfaces.size() != n) {
    program.consumed_surfaces.resize(n);
  }

  std::unordered_map<std::string_view, size_t> nominal_unit;
  std::unordered_map<std::string_view, std::pair<size_t, const Function*>>
      fn_by_link;
  std::unordered_map<std::string_view, size_t> const_by_link;
  std::unordered_map<const Function*, size_t> unit_of_fn;
  std::vector<uint8_t> unit_has_inline_or_const(n, 0);
  std::vector<std::unordered_set<std::string_view>> unit_inline_const_names(n);
  for (size_t u = 0; u < n; ++u) {
    if (!program.units[u]) {
      continue;
    }
    const auto& m = program.units[u]->module;
    for (const auto& s : m.structures) {
      if (!s.type.name.empty()) {
        nominal_unit.emplace(s.type.name.str(), u);
      }
    }
    for (const auto& e : m.enumerations) {
      if (!e.type.name.empty()) {
        nominal_unit.emplace(e.type.name.str(), u);
      }
    }
    for (const auto& c : m.constants) {
      if (!c.link_name.empty()) {
        const_by_link.emplace(c.link_name, u);
      }
      if (c.public_symbol) {
        unit_has_inline_or_const[u] = 1;
        unit_inline_const_names[u].insert(c.name);
      }
    }
    for (const auto& f : m.functions) {
      unit_of_fn.emplace(&f, u);
      if (!f.link_name.empty()) {
        fn_by_link.emplace(f.link_name, std::pair{u, &f});
      }
      if (f.const_fn) {
        unit_has_inline_or_const[u] = 1;
        unit_inline_const_names[u].insert(f.name);
      }
    }
    for (const auto& fp : m.synthesized_methods) {
      if (fp) {
        unit_of_fn.emplace(fp.get(), u);
        if (!fp->link_name.empty()) {
          fn_by_link.emplace(fp->link_name, std::pair{u, fp.get()});
        }
      }
    }
  }

  const uint8_t m_decl = surface_facet_mask(SurfaceFacet::Decl);
  const uint8_t m_layout = surface_facet_mask(SurfaceFacet::Layout);
  const uint8_t m_borrow = surface_facet_mask(SurfaceFacet::BorrowExport);
  const uint8_t m_inline = surface_facet_mask(SurfaceFacet::Inline);

  auto owner_of_nominal = [&](std::string_view name, const Structure*& st_out,
                              const Enumeration*& en_out) -> size_t {
    st_out = nullptr;
    en_out = nullptr;
    if (program.structures) {
      if (const auto sit = program.structures->find(std::string(name));
          sit != program.structures->end() && sit->second) {
        st_out =
            sit->second->instance_of ? sit->second->instance_of : sit->second;
      }
    }
    if (program.enumerations) {
      if (const auto eit = program.enumerations->find(std::string(name));
          eit != program.enumerations->end() && eit->second) {
        en_out =
            eit->second->instance_of ? eit->second->instance_of : eit->second;
      }
    }
    if (const auto it = nominal_unit.find(name); it != nominal_unit.end()) {
      return it->second;
    }
    if (st_out && !st_out->type.name.empty()) {
      if (const auto it = nominal_unit.find(st_out->type.name.str());
          it != nominal_unit.end()) {
        return it->second;
      }
    }
    if (en_out && !en_out->type.name.empty()) {
      if (const auto it = nominal_unit.find(en_out->type.name.str());
          it != nominal_unit.end()) {
        return it->second;
      }
    }
    return SIZE_MAX;
  };

  for (size_t u = 0; u < n; ++u) {
    if (!program.units[u] || program.units[u]->shipped_std ||
        program.units[u]->snapshot_hydrated || replayed(program, u)) {
      continue;
    }
    auto& mask_map = program.consumed_surfaces[u];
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
            const auto order = deep_import_order(program, queue[qi]);
            if (!order) {
              dep_error = order.error();
              return false;
            }
            for (const size_t dep : *order) {
              if (dep < n && dep != u && !program.units[dep]->shipped_std &&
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

    const auto unit_order = deep_import_order(program, u);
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
    for (const auto& [sym_name, sym] : program.units[u]->imported_symbols) {
      (void)sym_name;
      if (sym.unit < n &&
          unit_inline_const_names[sym.unit].contains(sym.name)) {
        mark(sym.unit, m_decl | m_inline);
      }
    }
    bool saw_folded_const = false;

    std::unordered_set<std::string> visited_layout_nominals;
    std::function<void(const Type&, bool)> mark_type = [&](const Type& t,
                                                           bool by_value) {
      if (t.form == Type::Array) {
        saw_folded_const = true;
      }
      if (t.form == Type::Named) {
        const Structure* st = nullptr;
        const Enumeration* en = nullptr;
        const size_t owner = owner_of_nominal(t.name.str(), st, en);
        if (owner != SIZE_MAX) {
          uint8_t bits = m_decl;
          if (by_value) {
            bits |= m_layout;
            if (t.contains_borrow() || (st && (st->linear || st->ref_struct)) ||
                (en && (en->linear || en->ref_enum))) {
              bits |= m_borrow;
            }
          }
          if ((st && !st->generics.empty()) || (en && !en->generics.empty()) ||
              (t.args && !t.args->empty())) {
            bits |= m_inline;
          }
          mark(owner, bits);
          if (by_value && visited_layout_nominals.insert(t.name.str()).second) {
            if (st) {
              for (const auto& f : st->fields) {
                mark_type(f.type, !f.type.reference() && !f.type.pointer());
              }
            } else if (en) {
              for (const auto& v : en->variants) {
                for (const auto& f : v.fields) {
                  mark_type(f.type, !f.type.reference() && !f.type.pointer());
                }
              }
            }
          }
        }
      }
      if (t.form == Type::SharedReference || t.form == Type::MutableReference ||
          t.form == Type::Pointer || t.form == Type::ConstPointer) {
        if (t.element) {
          mark_type(*t.element, false);
        }
      } else {
        if (t.element) {
          mark_type(*t.element, by_value);
        }
        if (t.error) {
          mark_type(*t.error, by_value);
        }
      }
      if (t.args) {
        for (const auto& a : *t.args) {
          mark_type(a.type, false);
        }
      }
      if (t.params) {
        for (const auto& p : *t.params) {
          mark_type(p, false);
        }
      }
    };

    std::function<void(const Expr&)> walk_expr;
    std::function<void(const Stmt&)> walk_stmt = [&](const Stmt& st) {
      if (st.kind == Stmt::Binding) {
        mark_type(st.type, !st.type.reference() && !st.type.pointer());
      }
      if (st.expr) {
        walk_expr(*st.expr);
      }
      if (st.condition) {
        walk_expr(*st.condition);
      }
      if (st.place) {
        walk_expr(*st.place);
      }
      if (st.init) {
        walk_stmt(*st.init);
      }
      if (st.increment) {
        walk_stmt(*st.increment);
      }
      for (const auto& child : st.statements) {
        if (child) {
          walk_stmt(*child);
        }
      }
      if (st.body) {
        walk_stmt(*st.body);
      }
      if (st.otherwise) {
        walk_stmt(*st.otherwise);
      }
    };
    walk_expr = [&](const Expr& e) {
      if ((e.kind != Expr::Integer && e.kind != Expr::Boolean &&
           (e.constant || e.floating_constant)) ||
          e.kind == Expr::ArrayRepeat ||
          (e.kind == Expr::Integer && e.literal == Expr::Literal::Text &&
           e.type.string_view() && e.link_name.Empty()) ||
          (e.kind == Expr::Call && e.text == "static_assert") ||
          e.link_name == deferred_static_assert_mark) {
        saw_folded_const = true;
      }
      if (!e.link_name.Empty()) {
        if (const auto cit = const_by_link.find(e.link_name);
            cit != const_by_link.end()) {
          mark(cit->second, m_decl | m_inline);
        }
      }
      const bool reads_layout =
          e.kind == Expr::Initializer || e.kind == Expr::Variant ||
          e.kind == Expr::Match || e.kind == Expr::Member ||
          e.kind == Expr::New || e.kind == Expr::Temporary ||
          e.kind == Expr::PlaceValue || e.kind == Expr::ArrayLiteral ||
          e.kind == Expr::ArrayRepeat;
      mark_type(e.type,
                reads_layout || (!e.type.reference() && !e.type.pointer()));
      if (e.kind == Expr::Cast) {
        mark_type(e.cast_type, true);
      }
      if (e.kind == Expr::Call || e.kind == Expr::MethodCall) {
        size_t callee_unit = SIZE_MAX;
        const Function* callee = nullptr;
        if (e.instance_call && e.instance_call->generic) {
          callee = e.instance_call->generic;
          if (const auto fit = unit_of_fn.find(callee);
              fit != unit_of_fn.end()) {
            callee_unit = fit->second;
          }
          for (const auto& ga : e.instance_call->args) {
            mark_type(ga, true);
          }
        } else if (!e.link_name.Empty()) {
          if (const auto lit = fn_by_link.find(e.link_name);
              lit != fn_by_link.end()) {
            callee_unit = lit->second.first;
            callee = lit->second.second;
          }
        }
        if (callee && callee_unit != SIZE_MAX) {
          uint8_t bits = m_decl;
          if (callee->inline_hint == "inline" ||
              inline_projection(*callee) != nullptr || callee->const_fn ||
              !callee->generics.empty() || callee->owner_generics != 0 ||
              e.instance_call != nullptr) {
            bits |= m_inline;
          }
          const bool mut_or_borrow_param =
              std::ranges::any_of(callee->parameters, [](const Parameter& p) {
                return p.type.form == Type::MutableReference ||
                       (p.type.reference() && p.type.element &&
                        p.type.element->contains_borrow());
              });
          if (callee->receiver || callee->exported_receiver_view.active ||
              callee->borrow_source || callee->borrow_carried ||
              callee->store_into || mut_or_borrow_param ||
              callee->result.contains_borrow() ||
              std::ranges::any_of(callee->replaces_parameters,
                                  [](bool b) { return b; })) {
            bits |= m_borrow;
          }
          mark(callee_unit, bits);
        }
      }
      if (e.count) {
        walk_expr(*e.count);
      }
      for (const auto& arg : e.args) {
        if (arg) {
          walk_expr(*arg);
        }
      }
      for (const auto& arm : e.arms) {
        if (arm) {
          if (arm->guard) {
            walk_expr(*arm->guard);
          }
          if (arm->expr) {
            walk_expr(*arm->expr);
          }
          if (arm->body) {
            walk_stmt(*arm->body);
          }
        }
      }
    };

    const auto& mod = program.units[u]->module;
    for (const auto& st : mod.structures) {
      for (const auto& fld : st.fields) {
        mark_type(fld.type, !fld.type.reference() && !fld.type.pointer());
      }
    }
    for (const auto& en : mod.enumerations) {
      for (const auto& v : en.variants) {
        for (const auto& fld : v.fields) {
          mark_type(fld.type, !fld.type.reference() && !fld.type.pointer());
        }
      }
    }
    for (const auto& f : mod.functions) {
      for (const auto& p : f.parameters) {
        mark_type(p.type, false);
      }
      mark_type(f.result, false);
      if (f.body) {
        walk_stmt(*f.body);
      }
    }
    for (const auto& fp : mod.synthesized_methods) {
      if (fp) {
        for (const auto& p : fp->parameters) {
          mark_type(p.type, false);
        }
        mark_type(fp->result, false);
        if (fp->body) {
          walk_stmt(*fp->body);
        }
      }
    }
    for (const auto& c : mod.constants) {
      mark_type(c.type, !c.type.reference() && !c.type.pointer());
      if (c.expr) {
        // Checker::constant replaces a const fn's composite result with a
        // literal tree, erasing the callee link. Source literals and aliases
        // take the late path instead, so they need no additional inline
        // dependency here.
        if (!c.late && composite_constant(c)) {
          saw_folded_const = true;
        }
        walk_expr(*c.expr);
      }
    }
    for (const auto& g : mod.globals) {
      mark_type(g.type, !g.type.reference() && !g.type.pointer());
      if (g.initializer) {
        walk_expr(*g.initializer);
      }
    }
    if (saw_folded_const) {
      const auto order = deep_import_order(program, u);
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
