#include "sema/passes/language_items.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
// A recovered source overlay and a hydrated snapshot take the same path here. A
// declaration must match both the sealed annotation and its shipped home.
const BuiltinAnnotation* LanguageItemMarker(const Unit& unit,
                                            const auto& decl,
                                            SemaBailKind& bail) {
  const BuiltinAnnotation* marker = nullptr;
  for (const auto& a : decl.annotations) {
    if (a.space == "runtime" && a.name == "lang_item") {
      if (!unit.shipped_std) {
        bail = FailNonThrowing(
            *unit.source, "E0801",
            "@runtime::lang_item requires a declaration in shipped std",
            a.span);
        return nullptr;
      }
      if (marker) {
        bail = FailNonThrowing(*unit.source, "E0801",
                               "duplicate @runtime::lang_item", a.span);
        return nullptr;
      }
      marker = &a;
    }
  }
  return marker;
}

template <typename Decl>
SemaBailKind BindLanguageItem(
    const Unit& unit, const Decl& decl, LangItemKind kind,
    std::array<const Decl*, lang_item_specs.size()>& slots) {
  SemaBailKind bail = SemaBailKind::kNone;
  const auto* marker = LanguageItemMarker(unit, decl, bail);
  if (bail != SemaBailKind::kNone) {
    return bail;
  }
  if (!unit.shipped_std) {
    return SemaBailKind::kNone;
  }
  for (const auto& spec : lang_item_specs) {
    const bool home =
        unit.module.name == spec.module() && decl.name == spec.name();
    if (!marker || marker->text != spec.name()) {
      if (home && !marker) {
        return FailNonThrowing(*unit.source, "E0801",
                               "missing @runtime::lang_item on " + decl.name,
                               decl.span);
      }
      continue;
    }
    const std::string name(spec.name());
    if (!home || kind != spec.kind || decl.generics.size() != spec.arity ||
        !decl.public_symbol) {
      std::string module(spec.module());
      for (auto dot = module.find('.'); dot != std::string::npos;
           dot = module.find('.')) {
        module.replace(dot, 1, "::");
      }
      const auto* label = spec.kind == LangItemKind::Interface   ? "interface "
                          : spec.kind == LangItemKind::Enum      ? "enum "
                          : spec.kind == LangItemKind::RefStruct ? "ref struct "
                          : spec.kind == LangItemKind::CStruct   ? "c struct "
                                                                 : "struct ";
      std::string message = "lang item '";
      message.append(name).append("' is the `").append(label).append(name);
      message.append("` of ").append(module);
      return FailNonThrowing(*unit.source, "E0801", std::move(message),
                             marker->span);
    }
    auto& slot = slots[static_cast<size_t>(spec.id)];
    if (slot && slot != &decl) {
      return FailNonThrowing(*unit.source, "E0801",
                             "duplicate lang item '" + name + "'",
                             marker->span);
    }
    slot = &decl;
    return SemaBailKind::kNone;
  }
  if (marker) {
    return FailNonThrowing(*unit.source, "E0801", "unknown lang item",
                           marker->span);
  }
  return SemaBailKind::kNone;
}

SemaBailKind BindFunctionLanguageItem(Program& program, const Unit& unit,
                                      Function& f) {
  f.reflect_slot = reflect_items.size();
  f.contract_slot = contract_items.size();
  SemaBailKind bail = SemaBailKind::kNone;
  const auto* marker = LanguageItemMarker(unit, f, bail);
  if (bail != SemaBailKind::kNone) {
    return bail;
  }
  const bool reflect_home =
      unit.shipped_std && unit.module.name == reflect_module;
  if (reflect_home ||
      (marker && std::ranges::any_of(reflect_items, [&](const auto& spec) {
         return spec.marker == marker->text;
       }))) {
    for (size_t i = 0; i < reflect_items.size(); ++i) {
      const auto& spec = reflect_items[i];
      if (!marker || marker->text != spec.marker) {
        if (reflect_home && !marker && f.name == spec.name) {
          return FailNonThrowing(*unit.source, "E0801",
                                 "missing @runtime::lang_item on " + f.name,
                                 f.span);
        }
        continue;
      }
      // Hydrated methods already include their owner's generics. Fresh
      // methods acquire them later in AdoptOwnerGenerics.
      const auto dot = spec.name.find('.');
      const bool method = dot != std::string_view::npos;
      const bool self =
          !f.parameters.empty() && f.parameters.front().name == "self";
      // Both descriptor methods validate annotation argument 1, after
      // the single type parameter introduced by the descriptor.
      const bool owner =
          !method ||
          std::ranges::any_of(unit.module.structures, [&](const auto& s) {
            return s.name == spec.name.substr(0, dot) &&
                   s.generics.size() == 1 && s.public_symbol;
          });
      if (!reflect_home || !owner || f.name != spec.name || !f.public_symbol ||
          f.package_only || unit.module.is_std_only(f.name) || f.builtin ||
          f.async_function ||
          f.generics.size() != f.owner_generics + spec.arity ||
          f.parameters.size() != spec.parameters || self != method ||
          (method && f.parameters.front().type.form != Type::SharedReference)) {
        return FailNonThrowing(*unit.source, "E0801",
                               "lang item '" + *marker->text + "' is the `fn " +
                                   std::string(spec.name) + "` of std::reflect",
                               marker->span);
      }
      auto& slot = program.reflect_declarations[i];
      if (slot && slot != &f) {
        return FailNonThrowing(*unit.source, "E0801",
                               "duplicate lang item '" + *marker->text + "'",
                               marker->span);
      }
      slot = &f;
      f.reflect_slot = static_cast<uint8_t>(i);
      return SemaBailKind::kNone;
    }
  }
  for (size_t i = 0; i < contract_items.size(); ++i) {
    const auto& spec = contract_items[i];
    const bool home = unit.shipped_std && unit.module.name == spec.module;
    if (!marker || marker->text != spec.marker) {
      if (home && !marker && f.name == spec.name) {
        return FailNonThrowing(*unit.source, "E0801",
                               "missing @runtime::lang_item on " + f.name,
                               f.span);
      }
      continue;
    }
    const auto dot = spec.name.find('.');
    const bool method = dot != std::string_view::npos;
    const bool self =
        !f.parameters.empty() && f.parameters.front().name == "self";
    if (!home || f.name != spec.name || !f.public_symbol || f.package_only ||
        unit.module.is_std_only(f.name) || f.builtin || f.async_function ||
        f.generics.size() != f.owner_generics + spec.arity ||
        f.parameters.size() != spec.parameters || self != method) {
      std::string module_display(spec.module);
      for (auto pos = module_display.find('.'); pos != std::string::npos;
           pos = module_display.find('.')) {
        module_display.replace(pos, 1, "::");
      }
      return FailNonThrowing(
          *unit.source, "E0801",
          "lang item '" + *marker->text + "' is the `fn " +
              std::string(spec.name) + "` of " + module_display,
          marker->span);
    }
    auto& slot = program.contract_declarations[i];
    if (slot && slot != &f) {
      return FailNonThrowing(*unit.source, "E0801",
                             "duplicate lang item '" + *marker->text + "'",
                             marker->span);
    }
    slot = &f;
    f.contract_slot = static_cast<uint8_t>(i);
    for (auto& gp : f.generics) {
      for (const auto& b : gp.bounds) {
        if (b == "NoDrop") {
          gp.no_drop_bound = true;
        } else if (b == "Owned") {
          gp.owned_bound = true;
        }
      }
    }
    return SemaBailKind::kNone;
  }
  if (marker) {
    return FailNonThrowing(*unit.source, "E0801", "unknown function lang item",
                           marker->span);
  }
  return SemaBailKind::kNone;
}

SemaBailKind BindBuiltin(Program& program, const Unit& unit,
                         Function& function) {
  function.builtin_slot = builtin_roles.size();
  if (!unit.shipped_std) {
    return FailNonThrowing(
        *unit.source, "E0801",
        "@runtime::builtin attaches to fn declarations in shipped std",
        function.span);
  }
  for (size_t slot = 0; slot < builtin_roles.size(); ++slot) {
    const auto& role = builtin_roles[slot];
    if (role.name != function.name || role.module() != unit.module.name) {
      continue;
    }
    if (program.builtin_declarations[slot]) {
      return FailNonThrowing(*unit.source, "E0801",
                             "duplicate runtime builtin '" + function.name +
                                 "'",
                             function.span);
    }
    program.builtin_declarations[slot] = &function;
    function.builtin_slot = static_cast<uint8_t>(slot);
    return SemaBailKind::kNone;
  }
  return FailNonThrowing(*unit.source, "E0801",
                         "unknown runtime builtin '" + function.name + "' in " +
                             unit.module.name,
                         function.span);
}

}  // namespace
void BindLanguageItems(Program& program, DeclarationRecovery& recovery) {
  size_t struct_count = 0, enum_count = 0;
  program.lang_structs.fill(nullptr);
  program.lang_enums.fill(nullptr);
  program.lang_interfaces.fill(nullptr);
  program.builtin_declarations.fill(nullptr);
  program.reflect_declarations.fill(nullptr);
  program.contract_declarations.fill(nullptr);
  for (const auto& unit : program.units) {
    struct_count += unit->module.structures.size();
    enum_count += unit->module.enumerations.size();
    // Rebind before skipping hydrated or unchanged units. Snapshots store
    // the annotation and generic template, never an address into a Program.
    for (auto& structure : unit->module.structures) {
      if (unit->shipped_std || !structure.annotations.empty()) {
        recovery.Check(*unit->source, structure, [&]() -> SemaBailKind {
          const auto kind = structure.ref_struct ? LangItemKind::RefStruct
                            : structure.c_layout ? LangItemKind::CStruct
                                                 : LangItemKind::Struct;
          return BindLanguageItem(*unit, structure, kind, program.lang_structs);
        });
      }
    }
    for (auto& enumeration : unit->module.enumerations) {
      if (unit->shipped_std || !enumeration.annotations.empty()) {
        recovery.Check(*unit->source, enumeration, [&]() -> SemaBailKind {
          return BindLanguageItem(*unit, enumeration, LangItemKind::Enum,
                                  program.lang_enums);
        });
      }
    }
    for (auto& interface : unit->module.interfaces) {
      if (unit->shipped_std || !interface.annotations.empty()) {
        recovery.Check(*unit->source, interface, [&]() -> SemaBailKind {
          return BindLanguageItem(*unit, interface, LangItemKind::Interface,
                                  program.lang_interfaces);
        });
      }
    }
    for (auto& function : unit->module.functions) {
      if (!function.annotations.empty() || unit->shipped_std) {
        recovery.Check(*unit->source, function, [&]() -> SemaBailKind {
          return BindFunctionLanguageItem(program, *unit, function);
        });
      }
      if (function.builtin) {
        recovery.Check(*unit->source, function, [&]() -> SemaBailKind {
          return BindBuiltin(program, *unit, function);
        });
      }
    }
  }
  program.structures->reserve(program.structures->size() + struct_count);
  program.enumerations->reserve(program.enumerations->size() + enum_count);
}

}  // namespace Agni
