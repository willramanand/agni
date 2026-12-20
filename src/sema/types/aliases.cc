#include "sema/types/aliases.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/member_lookup.h"

namespace Agni {

TypeAlias* FindAlias(Module& module, const std::string& name) {
  if (!module.alias_index) {
    std::fputs("internal error: type alias lookup before the declare pass\n",
               stderr);
    std::fflush(stderr);
    std::abort();
  }
  auto found = module.alias_index->find(name);
  return found == module.alias_index->end() ? nullptr
                                            : &module.aliases[found->second];
}
Unit& OwnerUnit(Program& program, const Module& module) {
  if (program.check_index) {
    if (Unit* owner = program.check_index->Declarations().UnitFor(module)) {
      return *owner;
    }
  }
  for (auto& unit : program.units) {
    if (&unit->module == &module) {
      return *unit;
    }
  }
  std::fputs("internal error: type alias module has no unit\n", stderr);
  std::fflush(stderr);
  std::abort();
}
std::optional<VisibleAlias> FindVisibleAlias(Program& program, Unit& unit,
                                             const std::string& name) {
  const auto selected = FindModuleMember(program, unit, name);
  if (!selected && name.find('.') != std::string::npos) {
    return {};
  }
  Module* target = selected ? selected->first : &unit.module;
  const std::string& member = selected ? selected->second : name;
  if (!target->alias_index) {
    return {};
  }
  const auto* alias = FindAlias(*target, member);
  if (!alias || (target != &unit.module && !alias->public_symbol)) {
    return {};
  }
  return VisibleAlias{OwnerUnit(program, *target), *alias};
}
WrittenType ExpandWrittenAlias(Program& program, Unit& unit,
                               const Type& written) {
  WrittenType current{&written, &unit};
  for (;;) {
    if (current.type->form != Type::Named || current.type->args ||
        current.type->name == "bool") {
      return current;
    }
    auto alias =
        FindVisibleAlias(program, *current.scope, current.type->name.str());
    if (!alias || !alias->alias.generics.empty()) {
      return current;
    }
    current = {&alias->alias.target, const_cast<Unit*>(&alias->owner)};
  }
}
// Whether a written C-boundary type is native `bool`, spelled directly or
// through type aliases; `c_bool` (bool inside Agni, `_Bool` at the boundary)
// and its aliases are not.
bool SpellsNativeBool(Program& program, Unit& unit, const Type& written) {
  const Type& type = *ExpandWrittenAlias(program, unit, written).type;
  return type.form == Type::Named && !type.args && type.name == "bool";
}

namespace {
// IS1 A7 slice 2 (D726): one spelling-independent text per written type, so a
// qualifier read through an import alias, a module path or a type alias
// (`o::Mul<F>`, `m::Vec3`) compares equal to its declaration's (`Mul<f32>`).
// Unresolved names keep their text; a const value argument has no canonical
// text (nullopt: only the written spelling matches).
std::optional<std::string> SpellingKeyAtDepth(Program& program, Unit& unit,
                                              const Type& type, int depth) {
  if (depth > 64) {
    return std::nullopt;  // an alias cycle; resolve_type reports it
  }
  if (type.form != Type::Named) {
    // A leaf form keeps its name (`T` / `U` of Type::Parameter differ).
    std::string text =
        std::to_string(static_cast<int>(type.form)) + '(' + type.name.str();
    if (type.element) {
      auto element =
          SpellingKeyAtDepth(program, unit, *type.element, depth + 1);
      if (!element) {
        return std::nullopt;
      }
      text += *element;
    }
    if (type.error) {
      auto error = SpellingKeyAtDepth(program, unit, *type.error, depth + 1);
      if (!error) {
        return std::nullopt;
      }
      text += ',' + *error;
    }
    if (type.form == Type::Array) {
      text += '[' +
              (type.length_text.Empty() ? std::to_string(type.length)
                                        : type.length_text.Str()) +
              ']';
    }
    return text + ')';
  }
  std::string args;
  if (type.args) {
    for (const auto& a : *type.args) {
      if (a.value) {
        return std::nullopt;
      }
      auto text = SpellingKeyAtDepth(program, unit, a.type, depth + 1);
      if (!text) {
        return std::nullopt;
      }
      args += (args.empty() ? "<" : ",") + *text;
    }
    args += args.empty() ? "" : ">";
  }
  const std::string name = type.name.str();
  const auto member = FindModuleMember(program, unit, name);
  const Module* home = member ? member->first : &unit.module;
  const std::string& local = member ? member->second : name;
  for (const auto& alias : home->aliases) {
    if (alias.name == local && alias.generics.empty() && !type.args) {
      Unit* owner = FindDeclaringUnit(program, *home);
      return owner
                 ? SpellingKeyAtDepth(program, *owner, alias.target, depth + 1)
                 : std::nullopt;
    }
  }
  const bool declared =
      std::ranges::any_of(home->structures,
                          [&](const auto& s) { return s.name == local; }) ||
      std::ranges::any_of(home->enumerations,
                          [&](const auto& e) { return e.name == local; }) ||
      std::ranges::any_of(home->interfaces,
                          [&](const auto& i) { return i.name == local; });
  if (declared || home != &unit.module) {
    return home->name + "::" + local + args;
  }
  return name + args;  // a primitive or an unknown name
}
}  // namespace
std::optional<std::string> SpellingKey(Program& program, Unit& unit,
                                       const Type& type) {
  return SpellingKeyAtDepth(program, unit, type, 0);
}
}  // namespace Agni
