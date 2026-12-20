#include "sema/passes/declare.h"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/StringHash.hpp"
#include "language/LangItems.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/qualified_member.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/owner.h"
#include "sema/generics/parameters.h"
#include "sema/member_lookup.h"
#include "sema/passes/c_symbols.h"
#include "sema/passes/conformance_declarations.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/language_items.h"
#include "sema/passes/marker_declarations.h"
#include "sema/passes/units.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "typed_walk.hpp"

namespace Agni {

namespace {
// One module namespace survives through conformance statement preparation.
// The caller keeps the unit's arena active until both stages complete.
class UnitDeclarations {
 public:
  UnitDeclarations(Program& program, Unit& unit, DeclarationRecovery& recovery)
      : program_(program), unit_(unit), recovery_(recovery) {}
  void DeclareItems();
  void DeclareFunctions(LexicalBinders& lexical_binders, CSymbolTable& symbols);

 private:
  [[nodiscard]] SemaBailKind DeclareName(const std::string& name, Span span,
                                         bool placeholder);
  Program& program_;
  Unit& unit_;
  DeclarationRecovery& recovery_;
  // A parser placeholder yields to the first real declaration (D227).
  std::map<std::string, bool> names_;
};

void RegisterHydratedSymbols(Unit& unit, CSymbolTable& symbols,
                             DeclarationRecovery& recovery) {
  auto& source = *unit.source;
  for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
    const auto& f = unit.module.functions[fi];
    if (f.c_abi == Function::CAbi::Extern ||
        f.c_abi == Function::CAbi::Export) {
      const auto outcome = RecoverNonThrowing(source, [&]() -> SemaBailKind {
        return symbols.RegisterHydratedFunction(unit, fi);
      });
      if (outcome.bail != SemaBailKind::kNone) {
        recovery.Stop(outcome.bail);
        return;
      }
    }
  }
  for (const auto& g : unit.module.globals) {
    if (g.c_extern && !g.link_name.empty()) {
      const auto outcome = RecoverNonThrowing(source, [&]() -> SemaBailKind {
        return symbols.RegisterGlobal(unit, g);
      });
      if (outcome.bail != SemaBailKind::kNone) {
        recovery.Stop(outcome.bail);
        return;
      }
    }
  }
}
SemaBailKind UnitDeclarations::DeclareName(const std::string& name, Span span,
                                           bool placeholder) {
  auto& source = *unit_.source;
  const bool reserved = Type{name}.bits() || name == "void" ||
                        name == "Result" || name == "Slice" ||
                        name == "SliceMut";
  if (!reserved) {
    auto [found, fresh] = names_.try_emplace(name, placeholder);
    if (fresh) {
      return SemaBailKind::kNone;
    }
    // A clash with a placeholder is a cascade of its syntax error: the
    // placeholder yields silently, a real declaration takes the name over.
    if (placeholder) {
      return SemaBailKind::kPoisoned;
    }
    if (found->second) {
      found->second = false;
      return SemaBailKind::kNone;
    }
  }
  return FailNonThrowing(
      source, "E0101", "duplicate or reserved declaration name '" + name + "'",
      span);
}
void UnitDeclarations::DeclareItems() {
  auto& unit = unit_;
  auto& program = program_;
  auto& source = *unit.source;
  for (const auto& import : unit.module.imports) {
    const auto outcome = RecoverNonThrowing(source, [&]() -> SemaBailKind {
      return DeclareName(import.alias, import.span, false);
    });
    if (outcome.bail != SemaBailKind::kNone) {
      recovery_.Stop(outcome.bail);
      return;
    }
  }
  for (auto& structure : unit.module.structures) {
    recovery_.Enter(source, structure, [&]() -> SemaBailKind {
      if (const auto bail =
              DeclareName(structure.name, structure.span, structure.placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      structure.module_name = unit.module.name;
      structure.type = Type{unit.module.name + "." + structure.name};
      structure.type.traits = std::make_shared<TypeTraits>();
      for (const auto id :
           {LangItem::StringView, LangItem::CStr, LangItem::WStr}) {
        if (program.is_lang_item(id, &structure)) {
          structure.type.traits->literal = lang_item_spec(id).literal;
        }
      }
      structure.type.traits->never_drops =
          program.is_lang_item(LangItem::Uninit, &structure);
      structure.type.traits->interior_root =
          program.is_lang_item(LangItem::InteriorMut, &structure);
      structure.type.traits->borrows = structure.ref_struct;
      structure.type.traits->linear_root = structure.linear;
      structure.type.traits->linear = structure.linear;
      structure.type.traits->copyable = !structure.linear;
      (*program.structures)[structure.type.name] = &structure;
      if (DeclareTypeGenerics(unit, structure.generics)) {
        structure.generic_unit = &unit;
        structure.written_fields.clear();
        for (const auto& field : structure.fields) {
          structure.written_fields.push_back(field.type);
        }
      }
      return SemaBailKind::kNone;
    });
  }
  for (auto& enumeration : unit.module.enumerations) {
    recovery_.Enter(source, enumeration, [&]() -> SemaBailKind {
      if (const auto bail = DeclareName(enumeration.name, enumeration.span,
                                        enumeration.placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      enumeration.module_name = unit.module.name;
      enumeration.type = Type{unit.module.name + '.' + enumeration.name};
      enumeration.type.traits = std::make_shared<TypeTraits>();
      enumeration.type.traits->enumeration = true;
      // R4-13 (D948): a `ref enum` holds its payloads' loans (ref struct
      // rules).
      enumeration.type.traits->borrows = enumeration.ref_enum;
      enumeration.type.traits->linear_root = enumeration.linear;
      enumeration.type.traits->linear = enumeration.linear;
      enumeration.type.traits->copyable = !enumeration.linear;
      (*program.enumerations)[enumeration.type.name] = &enumeration;
      if (DeclareTypeGenerics(unit, enumeration.generics)) {
        enumeration.generic_unit = &unit;
        enumeration.written_fields.clear();
        for (const auto& variant : enumeration.variants) {
          auto& types = enumeration.written_fields.emplace_back();
          for (const auto& field : variant.fields) {
            types.push_back(field.type);
          }
        }
      }
      return SemaBailKind::kNone;
    });
  }
  auto& module = unit.module;
  // An `extern C let / var` shares the module item namespace (a function or
  // constant of the same name is E0101); bind_foreign binds the scope entry
  // later.
  for (auto& global : module.globals) {
    if (global.c_extern || global.is_static) {
      const auto outcome = RecoverNonThrowing(source, [&]() -> SemaBailKind {
        return DeclareName(global.name, global.span, false);
      });
      if (outcome.bail != SemaBailKind::kNone) {
        recovery_.Stop(outcome.bail);
        return;
      }
    }
  }
  module.constant_index = std::make_unique<StringUnorderedMap<size_t>>();
  module.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
  module.constant_index->reserve(module.constants.size());
  module.alias_index->reserve(module.aliases.size());
  for (size_t i = 0; i < module.constants.size(); ++i) {
    recovery_.Enter(source, module.constants[i], [&]() -> SemaBailKind {
      if (const auto bail = DeclareName(module.constants[i].name,
                                        module.constants[i].span,
                                        module.constants[i].placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      (*module.constant_index)[module.constants[i].name] = i;
      return SemaBailKind::kNone;
    });
  }
  for (size_t i = 0; i < module.aliases.size(); ++i) {
    recovery_.Enter(source, module.aliases[i], [&]() -> SemaBailKind {
      if (const auto bail =
              DeclareName(module.aliases[i].name, module.aliases[i].span,
                          module.aliases[i].placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      (*module.alias_index)[module.aliases[i].name] = i;
      DeclareTypeGenerics(unit, module.aliases[i].generics, false);
      return SemaBailKind::kNone;
    });
  }
  for (auto& interface : unit.module.interfaces) {
    recovery_.Enter(source, interface, [&]() -> SemaBailKind {
      if (const auto bail =
              DeclareName(interface.name, interface.span, interface.placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      interface.module_name = unit.module.name;
      // c2 slice 4 (D571): unbounded type parameters, substituted per impl.
      std::set<std::string> parameters;
      for (const auto& g : interface.generics) {
        if (g.const_type || !g.bounds.empty()) {
          return FailNonThrowing(
              source, "E0901",
              "const parameters and bounds on interface parameters "
              "are not checked yet",
              g.span);
        }
        if (g.name == "Self" || !parameters.insert(g.name).second) {
          return FailNonThrowing(
              source, "E0101", "duplicate type parameter '" + g.name + "'",
              g.span);
        }
      }
      std::set<std::string> members;
      for (const auto& r : interface.requirements) {
        if (!r.body) {
          RefuseMemberGenerics(source, r.generics, "interface requirements");
        } else if (!r.generics.empty()) {
          std::set<std::string> rparams;
          for (const auto& g : r.generics) {
            if (g.const_type) {
              return FailNonThrowing(
                  source, "E0901",
                  "const parameters on interface default methods are "
                  "not checked yet",
                  g.span);
            }
            if (g.name == "Self" || parameters.contains(g.name) ||
                !rparams.insert(g.name).second) {
              return FailNonThrowing(
                  source, "E0101", "duplicate type parameter '" + g.name + "'",
                  g.span);
            }
          }
        }
        if (!members.insert(r.name).second) {
          return FailNonThrowing(
              source, "E0101", "duplicate interface member '" + r.name + "'",
              r.span);
        }
      }
      for (const auto& a : interface.types) {
        if (!members.insert(a.name).second) {
          return FailNonThrowing(
              source, "E0101", "duplicate interface member '" + a.name + "'",
              a.span);
        }
      }
      return SemaBailKind::kNone;
    });
  }
}
void UnitDeclarations::DeclareFunctions(LexicalBinders& lexical_binders,
                                        CSymbolTable& symbols) {
  auto& unit = unit_;
  auto& program = program_;
  auto& source = *unit.source;
  // A method's generic binders are complete after the ordinary and
  // conformance-statement declaration passes. Delay lifted signatures
  // until then. The parser's synthetic literal name survives AST replay.
  std::map<std::string, Function*, std::less<>> lifted;
  // Statement methods after inherent ones: a clash names the statement (D566).
  for (auto& f : unit.module.functions) {
    if (f.conformance_statement) {
      continue;
    }
    if (f.conformance_qualifier &&
        f.receiver_path->name.str().find('.') == std::string::npos) {
      // IS1 A6 (D701): `fn Vec3.Mul<f32>.mul` on a local type declares under
      // name + qualifier; check_conformances links it to the conformance.
      recovery_.Enter(source, f, [&]() -> SemaBailKind {
        if (!FindWrittenInterface(program, unit, *f.conformance_qualifier)) {
          return FailNonThrowing(
              source, "E0003",
              "'" + display_type(*f.conformance_qualifier) +
                  "' is not an interface; a member is 'fn Type.member' "
                  "or 'fn Type.Interface<A>.member'",
              f.span);
        }
        if (const auto bail =
                DeclareName(qualified_member_name(f), f.span, f.placeholder);
            bail != SemaBailKind::kNone) {
          return bail;
        }
        AdoptOwnerGenerics(program, unit, f, &source);
        DeclareGenerics(unit, f);
        return SemaBailKind::kNone;
      });
      continue;
    }
    if (f.receiver_path) {
      recovery_.Enter(source, f, [&]() -> SemaBailKind {
        if (f.conformance_qualifier) {
          // IS1 A6 slice 3 (D721): no statement reads like the qualifier.
          return FailNonThrowing(
              source, "E0413",
              "'" + qualified_member_name(f) +
                  "' is not a requirement of a conformance of " +
                  f.receiver_path->name.str() +
                  " (qualifier names no conformance statement here)",
              f.span);
        }
        // D707: legal only where a statement names the type (A3); with none,
        // the pre-IS1 message.
        return FailNonThrowing(
            source, "E0003",
            "define functions inside their module; members use "
            "'Type.member'",
            f.span);
      });
      continue;
    }
    recovery_.Enter(source, f, [&]() -> SemaBailKind {
      if (const auto bail = DeclareName(f.name, f.span, f.placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      AdoptOwnerGenerics(program, unit, f, &source);
      if (f.closure && !f.generics.empty()) {
        lifted.emplace(f.name, &f);
      } else {
        DeclareGenerics(unit, f);
      }
      return SemaBailKind::kNone;
    });
  }
  for (auto& f : unit.module.functions) {
    if (!f.conformance_statement) {
      continue;
    }
    recovery_.Enter(source, f, [&]() -> SemaBailKind {
      // IS1 A6 slice 3: a statement's qualified member keys by its qualifier.
      const auto key =
          f.conformance_qualifier ? qualified_member_name(f) : f.name;
      if (names_.contains(key)) {
        return FailNonThrowing(
            source, "E0416",
            "method '" + key +
                "' is already defined for this type (inherent or by "
                "another conformance); interfaces sharing a method "
                "name need "
                "distinct methods or an adapter type",
            f.span);
      }
      if (const auto bail = DeclareName(key, f.span, f.placeholder);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      RefuseMemberGenerics(source, f.generics, "conformance methods");
      // D479: a method of a statement for Holder takes Holder's params like `fn
      // Holder.m`.
      AdoptOwnerGenerics(program, unit, f, &source);
      if (f.owner_generics) {
        DeclareGenerics(unit, f);
      }
      return SemaBailKind::kNone;
    });
  }
  if (!lifted.empty()) {
    // Follow the literal references in each method, including nested
    // literals. Span overlap in synthetic bodies does not imply ownership.
    std::vector<Function*> pending;
    for (auto& f : unit.module.functions) {
      if (!f.generics.empty() && f.body && !f.closure && !f.poisoned) {
        pending.push_back(&f);
      }
    }
    while (!pending.empty() && !lifted.empty()) {
      auto& parent = *pending.back();
      pending.pop_back();
      const auto bind = [&](const Expr& e) {
        if (e.kind != Expr::Name || !e.text.starts_with("$closure")) {
          return;
        }
        const auto it = lifted.find(e.text);
        if (it == lifted.end()) {
          return;
        }
        auto& literal = *it->second;
        lifted.erase(it);
        // Copy before resolve_bounds, after declare_generics. This
        // keeps scoped type identity, owner then method argument
        // order, linear restrictions and any extra member bounds.
        lexical_binders.try_emplace(&parent);
        lexical_binders.try_emplace(&literal).first->second.parent = &parent;
        literal.generics = parent.generics;
        if (literal.body) {
          pending.push_back(&literal);
        }
      };
      typed_walk::walk_reach_stmt_impl(*parent.body, bind, [](const Type&) {});
    }
    for (const auto& [name, literal] : lifted) {
      recovery_.Enter(source, *literal,
                      [&] { DeclareGenerics(unit, *literal); });
    }
  }
  for (auto& f : unit.module.functions) {
    if (f.c_abi == Function::CAbi::Local) {
      // H6.1: the body form is an Agni fn (mangled below); only its convention
      // is foreign, so it takes no C symbol and no generics yet (H9.3d thunks).
      recovery_.Check(source, f, [&]() -> SemaBailKind {
        return CSymbolTable::CheckLocalAbi(unit, f);
      });
    } else if (f.c_abi == Function::CAbi::Export && !f.generics.empty()) {
      recovery_.Check(source, f, [&]() -> SemaBailKind {
        return CSymbolTable::CheckGenericExport(unit, f);
      });
    } else if (f.c_abi != Function::CAbi::None) {
      // R6a.1 (spec 14): the declared name is the linker name, unprefixed;
      // R6a.8: `@link::name("sym")` names it instead.
      f.link_name = CSymbolTable::LinkName(f.annotations, f.name);
      recovery_.Check(source, f, [&]() -> SemaBailKind {
        return symbols.RegisterFunction(unit, f);
      });
      continue;
    }
    f.link_name = "crux_fn_" + unit.module.name + '$' +
                  (f.conformance_qualifier ? qualified_member_name(f) : f.name);
  }
  for (auto& c : unit.module.constants) {
    c.link_name = "crux_const_" + unit.module.name + '$' + c.name;
  }
  for (auto& g : unit.module.globals) {
    if (g.is_static) {
      g.link_name = "crux_static_" + unit.module.name + '$' + g.name;  // H4.3
    }
  }
}

}  // namespace
void DeclareProgram(Program& program, const PhaseUnits& phase_units,
                    DeclarationRecovery& recovery,
                    LexicalBinders& lexical_binders, CSymbolTable& c_symbols) {
  BindLanguageItems(program, recovery);
  if (recovery.stopped()) {
    return;
  }
  for (size_t index = 0; index < program.units.size(); ++index) {
    if (phase_units.RootOnly() && index != 0) {
      continue;
    }
    auto& unit = program.units[index];
    // Phase 8A: register hydrated `shipped_std` units' C symbols in exact
    // `0..N-1` index order so `units[0]` registers first and `E0611` first/twin
    // ordering matches full check.
    if (phase_units.HasHydrated() && unit->snapshot_hydrated) {
      RegisterHydratedSymbols(*unit, c_symbols, recovery);
      if (recovery.stopped()) {
        return;
      }
      continue;
    }
    const ScopedUnitVisit visiting(program, unit.get());
    UnitDeclarations declarations(program, *unit, recovery);
    declarations.DeclareItems();
    if (recovery.stopped()) {
      return;
    }
    // IS1 A8 (D727): written owner args (`fn Holder<T>.m`) -> E0419 before
    // members bind.
    if (const auto bail = RejectExplicitOwnerArgs(program, *unit);
        bail != SemaBailKind::kNone) {
      recovery.Stop(bail);
      return;
    }
    // IS1 A3: statements `T impl I;` (with their `fn T.m` / `type T.Name`) join
    // the impl machinery before the methods declare; lists and other `type
    // T.Name` are check_conformances' (A2).
    RegisterMarkerOverrides(*unit, recovery);
    if (recovery.stopped()) {
      return;
    }
    BindConformanceStatements(program, *unit, recovery);
    if (recovery.stopped()) {
      return;
    }
    declarations.DeclareFunctions(lexical_binders, c_symbols);
    if (recovery.stopped()) {
      return;
    }
  }
}
}  // namespace Agni
