#include "sema/types/aliases.h"

#include <optional>
#include <stdexcept>
#include <string>

#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/member_lookup.h"

namespace crux {

TypeAlias* FindAlias(Module& module, const std::string& name) {
  if (!module.alias_index) {
    throw std::logic_error("type alias lookup before the declare pass");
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
  throw std::logic_error("type alias module has no unit");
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

}  // namespace crux
