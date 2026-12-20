#include "sema/passes/language_items.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "language/builtin_roles.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/passes/declaration_recovery.h"
#include "source/source_file.h"

namespace crux {

namespace {
// A recovered source overlay and a hydrated snapshot take the same path here. A
// declaration must match both the sealed annotation and its shipped home.
const BuiltinAnnotation* LanguageItemMarker(const Unit& unit,
                                            const auto& decl) {
  const BuiltinAnnotation* marker = nullptr;
  for (const auto& a : decl.annotations) {
    if (a.space == "runtime" && a.name == "lang_item") {
      if (!unit.shipped_std) {
        unit.source->fail(
            "E0801",
            "@runtime::lang_item requires a declaration in shipped std",
            a.span);
      }
      if (marker) {
        unit.source->fail("E0801", "duplicate @runtime::lang_item", a.span);
      }
      marker = &a;
    }
  }
  return marker;
}

template <typename Decl>
void BindLanguageItem(const Unit& unit, const Decl& decl, LangItemKind kind,
                      std::array<const Decl*, lang_item_specs.size()>& slots) {
  const auto* marker = LanguageItemMarker(unit, decl);
  if (!unit.shipped_std) {
    return;
  }
  for (const auto& spec : lang_item_specs) {
    const bool home =
        unit.module.name == spec.module() && decl.name == spec.name();
    if (!marker || marker->text != spec.name()) {
      if (home && !marker) {
        unit.source->fail(
            "E0801", "missing @runtime::lang_item on " + decl.name, decl.span);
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
      unit.source->fail("E0801", std::move(message), marker->span);
    }
    auto& slot = slots[static_cast<size_t>(spec.id)];
    if (slot && slot != &decl) {
      unit.source->fail("E0801", "duplicate lang item '" + name + "'",
                        marker->span);
    }
    slot = &decl;
    return;
  }
  if (marker) {
    unit.source->fail("E0801", "unknown lang item", marker->span);
  }
}

void BindFunctionLanguageItem(Program& program, const Unit& unit, Function& f) {
  f.reflect_slot = reflect_items.size();
  f.contract_slot = contract_items.size();
  const auto* marker = LanguageItemMarker(unit, f);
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
          unit.source->fail("E0801", "missing @runtime::lang_item on " + f.name,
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
        unit.source->fail("E0801",
                          "lang item '" + *marker->text + "' is the `fn " +
                              std::string(spec.name) + "` of std::reflect",
                          marker->span);
      }
      auto& slot = program.reflect_declarations[i];
      if (slot && slot != &f) {
        unit.source->fail("E0801",
                          "duplicate lang item '" + *marker->text + "'",
                          marker->span);
      }
      slot = &f;
      f.reflect_slot = static_cast<uint8_t>(i);
      return;
    }
  }
  for (size_t i = 0; i < contract_items.size(); ++i) {
    const auto& spec = contract_items[i];
    const bool home = unit.shipped_std && unit.module.name == spec.module;
    if (!marker || marker->text != spec.marker) {
      if (home && !marker && f.name == spec.name) {
        unit.source->fail("E0801", "missing @runtime::lang_item on " + f.name,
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
      unit.source->fail("E0801",
                        "lang item '" + *marker->text + "' is the `fn " +
                            std::string(spec.name) + "` of " + module_display,
                        marker->span);
    }
    auto& slot = program.contract_declarations[i];
    if (slot && slot != &f) {
      unit.source->fail("E0801", "duplicate lang item '" + *marker->text + "'",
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
    return;
  }
  if (marker) {
    unit.source->fail("E0801", "unknown function lang item", marker->span);
  }
}

void BindBuiltin(Program& program, const Unit& unit, Function& function) {
  function.builtin_slot = builtin_roles.size();
  if (!unit.shipped_std) {
    unit.source->fail(
        "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
        function.span);
  }
  for (size_t slot = 0; slot < builtin_roles.size(); ++slot) {
    const auto& role = builtin_roles[slot];
    if (role.name != function.name || role.module() != unit.module.name) {
      continue;
    }
    if (program.builtin_declarations[slot]) {
      unit.source->fail("E0801",
                        "duplicate runtime builtin '" + function.name + "'",
                        function.span);
    }
    program.builtin_declarations[slot] = &function;
    function.builtin_slot = static_cast<uint8_t>(slot);
    return;
  }
  unit.source->fail(
      "E0801",
      "unknown runtime builtin '" + function.name + "' in " + unit.module.name,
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
        recovery.Check(*unit->source, structure, [&] {
          const auto kind = structure.ref_struct ? LangItemKind::RefStruct
                            : structure.c_layout ? LangItemKind::CStruct
                                                 : LangItemKind::Struct;
          BindLanguageItem(*unit, structure, kind, program.lang_structs);
        });
      }
    }
    for (auto& enumeration : unit->module.enumerations) {
      if (unit->shipped_std || !enumeration.annotations.empty()) {
        recovery.Check(*unit->source, enumeration, [&] {
          BindLanguageItem(*unit, enumeration, LangItemKind::Enum,
                           program.lang_enums);
        });
      }
    }
    for (auto& interface : unit->module.interfaces) {
      if (unit->shipped_std || !interface.annotations.empty()) {
        recovery.Check(*unit->source, interface, [&] {
          BindLanguageItem(*unit, interface, LangItemKind::Interface,
                           program.lang_interfaces);
        });
      }
    }
    for (auto& function : unit->module.functions) {
      if (!function.annotations.empty() || unit->shipped_std) {
        recovery.Check(*unit->source, function, [&] {
          BindFunctionLanguageItem(program, *unit, function);
        });
      }
      if (function.builtin) {
        recovery.Check(*unit->source, function,
                       [&] { BindBuiltin(program, *unit, function); });
      }
    }
  }
  program.structures->reserve(program.structures->size() + struct_count);
  program.enumerations->reserve(program.enumerations->size() + enum_count);
}

}  // namespace crux
