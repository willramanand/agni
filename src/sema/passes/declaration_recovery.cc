#include "sema/passes/declaration_recovery.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni {

bool IsPoisonedNominal(const Program& program, const Type& type) {
  if (auto found = program.enumerations->find(type.name);
      found != program.enumerations->end()) {
    return found->second->poisoned;
  }
  auto found = program.structures->find(type.name);
  return found != program.structures->end() && found->second->poisoned;
}

namespace {
// Resolved types are bounded by the type nesting limit, so the recursion is
// too.
bool MentionsPoisoned(const Program& program, const Type& type) {
  return IsPoisonedNominal(program, type) ||
         (type.element && MentionsPoisoned(program, *type.element)) ||
         (type.error && MentionsPoisoned(program, *type.error));
}
}  // namespace

void DeclarationRecovery::Propagate(Program& program) {
  if (poisonings_ == propagated_) {
    return;
  }
  const auto fields = [&](const std::vector<Field>& list) {
    return std::any_of(list.begin(), list.end(), [&](const Field& field) {
      return MentionsPoisoned(program, field.type);
    });
  };
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto& unit : program.units) {
      for (auto& structure : unit->module.structures) {
        if (!structure.poisoned && fields(structure.fields)) {
          structure.poisoned = changed = true;
        }
      }
      for (auto& enumeration : unit->module.enumerations) {
        if (!enumeration.poisoned &&
            std::any_of(enumeration.variants.begin(),
                        enumeration.variants.end(),
                        [&](const Variant& variant) {
                          return fields(variant.fields);
                        })) {
          enumeration.poisoned = changed = true;
        }
      }
    }
  }
  for (auto& unit : program.units) {
    for (auto& alias : unit->module.aliases) {
      alias.poisoned =
          alias.poisoned ||
          (alias.resolved && MentionsPoisoned(program, *alias.resolved));
    }
    for (auto& function : unit->module.functions) {
      function.poisoned =
          function.poisoned || MentionsPoisoned(program, function.result) ||
          std::any_of(function.parameters.begin(), function.parameters.end(),
                      [&](const Parameter& p) {
                        return MentionsPoisoned(program, p.type);
                      });
    }
    for (auto& fp : unit->module.synthesized_methods) {
      fp->poisoned = fp->poisoned || MentionsPoisoned(program, fp->result) ||
                     std::any_of(fp->parameters.begin(), fp->parameters.end(),
                                 [&](const Parameter& p) {
                                   return MentionsPoisoned(program, p.type);
                                 });
    }
  }
  propagated_ = poisonings_;
}

void DeclarationRecovery::PoisonActive(Program& program,
                                       const std::set<std::string>& active) {
  for (const auto& name : active) {
    bool* poisoned = nullptr;
    if (auto found = program.enumerations->find(name);
        found != program.enumerations->end()) {
      poisoned = &found->second->poisoned;
    } else if (auto record = program.structures->find(name);
               record != program.structures->end()) {
      poisoned = &record->second->poisoned;
    }
    if (poisoned && !*poisoned) {
      *poisoned = true;
      ++poisonings_;
    }
  }
}

}  // namespace Agni
