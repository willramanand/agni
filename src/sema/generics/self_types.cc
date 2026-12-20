#include "sema/generics/self_types.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/associated_types.h"
#include "sema/body/worker_context.h"
#include "sema/generics/parameters.h"
#include "sema/generics/type_parameters.h"
#include "sema/types/resolve.h"
#include "source/Span.hpp"

namespace Agni {

// R9 step 1: `Self` / `Self.Name` inside a requirement's type arguments
// (`Poll<Self.Output>`) resolve with `Self` as one more type parameter, bound
// by `interface`, whose type is `self` (a bound parameter `T` -> projections
// `T.Name`).
bool SpellsSelf(const Type& t) {
  if (t.form == Type::Tuple && t.params) {
    return std::ranges::any_of(*t.params, SpellsSelf);
  }
  if (t.form == Type::Named) {
    return t.name == "Self" || t.name.starts_with("Self.") ||
           (t.args && std::ranges::any_of(*t.args, [](const auto& a) {
              return SpellsSelf(a.type);
            }));
  }
  return (t.element && SpellsSelf(*t.element)) ||
         (t.error && SpellsSelf(*t.error));
}
Type ResolveSelfArgs(Program& program, Unit& unit, const Interface* interface,
                     const Type& want, const Type& self, Span span) {
  std::vector<GenericParam> scope;
  if (const auto* active_params = ActiveTypeParameters(program)) {
    scope = *active_params;
  }
  GenericParam stand_in;
  stand_in.name = "Self";
  stand_in.type = self;
  if (interface) {
    stand_in.interfaces.emplace_back(&unit, interface);
  }
  scope.push_back(std::move(stand_in));
  const TypeParameters guard(program, scope);
  return ResolveType(program, unit, want, span);
}
bool AsyncRequirementBorrows(Program& program, Unit* owner,
                             const Interface& interface, const Function& r) {
  if (interface.poisoned) {
    return false;
  }
  const TypeParameters scope(program, interface.generics);
  const auto part_borrows = [&](const auto& self, const Type& t) -> bool {
    if (t.contains_borrow()) {
      return true;
    }
    if (!SpellsSelf(t)) {
      if (!owner) {
        return false;
      }
      const Type resolved = ResolveType(program, *owner, t, r.span);
      if (HasThreadBail()) {
        return false;
      }
      return resolved.contains_borrow();
    }
    if (t.form == Type::Named) {
      if (t.name.starts_with("Self.")) {
        const auto aname = t.name.str().substr(5);
        return aname.ends_with(".Op") ||
               std::ranges::any_of(interface.types, [&](const auto& a) {
                 return a.name == aname && a.ref;
               });
      }
      if (!owner || !t.args) {
        return false;
      }
      const Type resolved = ResolveSelfArgs(
          program, *owner, &interface, t,
          ScopedParameter(*owner, interface.span, "Self"), r.span);
      if (HasThreadBail()) {
        return false;
      }
      return resolved.contains_borrow();
    }
    if (t.form == Type::Tuple && t.params) {
      for (const Type& elem : *t.params) {
        const bool borrows = self(self, elem);
        if (HasThreadBail()) {
          return false;
        }
        if (borrows) {
          return true;
        }
      }
      return false;
    }
    if (t.form == Type::Result) {
      if (t.element) {
        const bool borrows = self(self, *t.element);
        if (HasThreadBail()) {
          return false;
        }
        if (borrows) {
          return true;
        }
      }
      if (t.error) {
        const bool borrows = self(self, *t.error);
        if (HasThreadBail()) {
          return false;
        }
        if (borrows) {
          return true;
        }
      }
      return false;
    }
    return t.element && self(self, *t.element);
  };
  for (const Parameter& rp : r.parameters) {
    const bool borrows = part_borrows(part_borrows, rp.type);
    if (HasThreadBail()) {
      return false;
    }
    if (borrows) {
      return true;
    }
  }
  return false;
}
void AppendAsyncOpProjections(Program& program, GenericParam& owner_param,
                              const Type& self_type, Unit* owner,
                              const Interface& interface, Span span,
                              const std::string& prefix) {
  const auto* operation = program.lang_interface(LangItem::Operation);
  Unit* op_unit = nullptr;
  if (operation) {
    for (const auto& u : program.units) {
      if (u->module.name == operation->module_name) {
        op_unit = u.get();
        break;
      }
    }
  }
  for (const auto& req : interface.requirements) {
    if (!req.async_function) {
      continue;
    }
    GenericParam q;
    q.name = prefix + req.name + ".Op";
    q.span = span;
    const bool borrows =
        AsyncRequirementBorrows(program, owner, interface, req);
    if (HasThreadBail()) {
      return;
    }
    q.type = projection_type(self_type, req.name + ".Op", borrows);
    if (operation && op_unit) {
      q.interfaces.emplace_back(op_unit, operation);
    }
    owner_param.projections.push_back(std::move(q));
  }
}

}  // namespace Agni
