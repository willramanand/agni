#include "sema/member_lookup.h"

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/imported_symbols.h"
#include "sema/name_lookup.h"

namespace crux {

namespace {
Unit* LookupUnit(const Program& program, const Module& module) {
  if (program.check_index) {
    return program.check_index->Declarations().UnitFor(module);
  }
  for (auto& u : program.units) {
    if (&u->module == &module) {
      return u.get();
    }
  }
  return nullptr;
}
}  // namespace
Unit* FindDeclaringUnit(Program& program, const Module& module) {
  return LookupUnit(program, module);
}
const Unit* FindDeclaringUnit(const Program& program, const Module& module) {
  return LookupUnit(program, module);
}

Module* ExactModule(Program& program, Unit& unit, const std::string& prefix) {
  // Every unit is owned mutable by `program`; exact_unit is const only to serve
  // the LSP.
  const auto* found = exact_unit(program, unit, prefix);
  return found ? &const_cast<Unit*>(found)->module : nullptr;
}
// `prefix::name` through a module import: the module and the member's name in
// it. A member the module only re-exports (`pub import`, R5.3d) resolves to the
// defining module and item; the module is null when `prefix` names no imported
// module.
std::pair<Module*, std::string> ExactMember(Program& program, Unit& unit,
                                            const std::string& prefix,
                                            const std::string& name) {
  const auto* found = exact_unit(program, unit, prefix);
  if (!found) {
    return {nullptr, name};
  }
  if (auto re = found->imported_symbols.find(name);
      found != &unit && re != found->imported_symbols.end() &&
      re->second.reexported) {
    return {&program.units[re->second.unit]->module, re->second.name};
  }
  return {&const_cast<Unit*>(found)->module, name};
}
std::optional<std::pair<Module*, std::string>> FindModuleMember(
    Program& program, Unit& unit, const std::string& name) {
  if (const auto* symbol = FindImportedSymbol(unit, name)) {
    return std::pair{&program.units[symbol->unit]->module, symbol->name};
  }
  auto boundary = name.find_last_of('.');
  while (boundary != std::string::npos) {
    if (const auto* symbol =
            FindImportedSymbol(unit, name.substr(0, boundary))) {
      return std::pair{&program.units[symbol->unit]->module,
                       symbol->name + name.substr(boundary)};
    }
    if (const auto* found =
            exact_unit(program, unit, name.substr(0, boundary))) {
      auto rest = name.substr(boundary + 1);
      // R5.3d: `facade::X` names what the facade's `pub import` re-exports: the
      // defining declaration (same identity), never a copy in the facade.
      const auto first = rest.find('.');
      if (auto re = found->imported_symbols.find(rest.substr(0, first));
          found != &unit && re != found->imported_symbols.end() &&
          re->second.reexported) {
        return std::pair{
            &program.units[re->second.unit]->module,
            re->second.name +
                (first == std::string::npos ? "" : rest.substr(first))};
      }
      return std::pair{&const_cast<Unit*>(found)->module, std::move(rest)};
    }
    boundary = boundary == 0 ? std::string::npos
                             : name.find_last_of('.', boundary - 1);
  }
  // A built-in type import (`import std::ffi::CStr;`, D780 / D785) binds no
  // symbol: its static members (`CStr.from_bytes_with_nul_unchecked`) live in
  // the lang item's leaf module.
  const auto root = name.find('.');
  if (const auto builtin = unit.builtin_types.find(name.substr(0, root));
      root != std::string::npos && builtin != unit.builtin_types.end()) {
    const std::string_view internal = lang_item_spec(builtin->second).path;
    const auto dot = internal.rfind('.');
    const std::string_view mod_name = internal.substr(0, dot);
    if (program.check_index) {
      const auto found =
          program.check_index->Declarations().UnitsNamed(mod_name);
      if (!found.empty()) {
        return std::pair{
            &found.front()->module,
            std::string(internal.substr(dot + 1)) + name.substr(root)};
      }
    } else {
      for (auto& candidate : program.units) {
        if (candidate->module.name == mod_name) {
          return std::pair{
              &candidate->module,
              std::string(internal.substr(dot + 1)) + name.substr(root)};
        }
      }
    }
  }
  return {};
}

// Resolve a statement's interface in its declaring unit. Both method
// registration and operator lookup need the same declaration through aliases.
const Interface* FindWrittenInterface(Program& program, Unit& unit,
                                      const Type& written) {
  const std::string path = written.name;
  Module* home = &unit.module;
  std::string name = path;
  if (auto dot = path.rfind('.'); dot != std::string::npos) {
    std::tie(home, name) =
        ExactMember(program, unit, path.substr(0, dot), path.substr(dot + 1));
  } else if (Module* imported = FindImportedInterface(program, unit, name)) {
    home = imported;
  }
  if (home) {
    for (const auto& candidate : home->interfaces) {
      if (candidate.name == name) {
        return &candidate;
      }
    }
  }
  return nullptr;
}

}  // namespace crux
