#include "sema/body/completion.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/symbols.h"
#include "sema/member_lookup.h"
#include "sema/types/aliases.h"

namespace Agni {

// The completion probe to fill when `name` (a '.'-joined path) ends in the
// probe identifier inside the root unit and nothing was recorded yet (D207);
// null otherwise.
CompletionProbe* OpenProbe(const Program& program, const Unit& unit,
                           std::string_view name) {
  if (!program.resolutions || !program.resolutions->probing ||
      program.resolutions->probe.kind != CompletionProbe::None ||
      program.units.empty() || program.units.front().get() != &unit) {
    return nullptr;
  }
  const auto dot = name.find_last_of('.');
  const auto last = dot == std::string_view::npos ? name : name.substr(dot + 1);
  return last == probe_identifier ? &program.resolutions->probe : nullptr;
}

namespace {
// Completion probe hooks (D207): called on lookup failure paths before the
// failure reports. A type-qualifier (`Struct`, `m::Enum`, an alias of either)
// as a nominal key; empty if none.
std::string ProbeNominal(Program& program, Unit& unit,
                         const std::string& name) {
  if (const auto alias = FindVisibleAlias(program, unit, name);
      alias && alias->alias.resolved) {
    return alias->alias.resolved->name;
  }
  Module* target = &unit.module;
  auto member = name;
  if (auto selected = FindModuleMember(program, unit, name)) {
    target = selected->first;
    member = selected->second;
  } else if (name.find('.') != std::string::npos) {
    return {};
  }
  return target->name + '.' + member;
}

}  // namespace
// A name or call path that failed to resolve.
void ProbeName(Program& program, Unit& unit, const BindingScopes& scopes,
               const BodySymbols& symbols, const std::string& name) {
  auto* probe = OpenProbe(program, unit, name);
  if (!probe) {
    return;
  }
  const auto dot = name.find_last_of('.');
  if (dot == std::string::npos) {
    probe->kind = CompletionProbe::Scope;
    std::set<std::string> seen;
    // scopes[0] holds module constants; the editor lists module items itself.
    for (size_t i = scopes.Size(); i-- > 1;) {
      std::vector<std::pair<std::string, std::string>> level;
      for (const auto& [local, binding] : scopes[i]) {
        if (!seen.insert(local).second) {
          continue;
        }
        const auto* declared = symbols.DeclarationFor(binding.id);
        level.emplace_back(
            local, declared
                       ? declared->detail
                       : std::string(binding.mut ? "var " : "let ") + local +
                             ": " +
                             display_diagnostic_type(program, binding.type));
      }
      std::ranges::sort(level, [](const auto& a, const auto& b) {
        return a.first < b.first;
      });
      for (auto& [local, detail] : level) {
        probe->locals.push_back({std::move(local), std::move(detail)});
      }
    }
    return;
  }
  const auto prefix = name.substr(0, dot);
  if (const auto* target = ExactModule(program, unit, prefix)) {
    probe->kind = CompletionProbe::Module;
    probe->module = target->name;
    return;
  }
  const auto key = ProbeNominal(program, unit, prefix);
  if (program.enumerations->contains(key)) {
    probe->kind = CompletionProbe::Variant;
    probe->type = key;
  } else if (program.structures->contains(key)) {
    probe->kind = CompletionProbe::TypeMember;
    probe->type = key;
  }
}
// `value.probe` / `value.probe()`: members of the value's (dereferenced) type.
void ProbeMember(const Program& program, const Unit& unit, Type type,
                 const std::string& name) {
  auto* probe = OpenProbe(program, unit, name);
  if (!probe) {
    return;
  }
  while (type.reference() || type.form == Type::Owner) {
    type = *type.element;
  }
  probe->kind = CompletionProbe::Member;
  probe->array = type.form == Type::Array;
  probe->type = program.structures->contains(type.name)
                    ? std::string(type.name)
                    : display_diagnostic_type(program, type);
}
void ProbeVariant(const Program& program, const Unit& unit,
                  const Enumeration& enumeration, const std::string& name) {
  if (auto* probe = OpenProbe(program, unit, name)) {
    probe->kind = CompletionProbe::Variant;
    probe->type = enumeration.type.name;
  }
}
void ProbeInitializer(const Program& program, const Unit& unit, const Expr& e,
                      size_t field) {
  if (auto* probe = OpenProbe(program, unit, e.field_names[field])) {
    probe->kind = CompletionProbe::InitializerField;
    probe->type = e.type.name;
    for (size_t i = 0; i < e.field_names.size(); ++i) {
      if (i != field) {
        probe->given.push_back(e.field_names[i]);
      }
    }
  }
}

}  // namespace Agni
