#include "sema/generics/callable_bounds.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/generics/parameter_lookup.h"
#include "sema/types/construction.h"

namespace Agni {

std::optional<FnConformance> ClosureFnConformance(Program& program,
                                                  const Type& argument) {
  if (argument.fn_pointer()) {
    if (argument.c_fn_pointer()) {
      return std::nullopt;
    }
    return FnConformance{argument};
  }
  if (const auto found = program.structures->find(argument.name.str());
      argument.form == Type::Named && found != program.structures->end() &&
      found->second->closure) {
    const Function& closure = *found->second->closure;
    std::vector<Type> params;
    for (size_t i = 1; i < closure.parameters.size(); ++i) {
      params.push_back(closure.parameters[i].type);
    }
    Type returned = closure.result;
    if (closure.async_function) {
      if (closure.generics.empty() && closure.async_op) {
        returned = closure.async_op->type;
      } else if (!closure.generics.empty() && closure.async_op &&
                 found->second->instance_of) {
        returned = InstantiateType(program, closure.async_op, nullptr,
                                   found->second->instance_args);
        if (HasThreadBail()) {
          return std::nullopt;
        }
      }
    }
    return FnConformance{
        Type::function_pointer(std::move(params), std::move(returned), false),
        found->second->closure_mutable, found->second->closure_once, &closure};
  }
  return std::nullopt;
}
bool SatisfiesFnBound(Program& program, const GenericParam& p, const Type& sig,
                      const Type& argument, const GenericParam* own) {
  const auto same = [&](const std::vector<Type>& params, const Type& result) {
    if (params.size() != sig.params->size() || result != *sig.element) {
      return false;
    }
    for (size_t i = 0; i < params.size(); ++i) {
      if (params[i] != (*sig.params)[i]) {
        return false;
      }
    }
    return true;
  };
  const auto kind_meets = [&](bool mutable_closure, bool once_closure) {
    return p.fn_bound_once ||
           (!once_closure && (p.fn_bound_mutable || !mutable_closure));
  };
  const auto closure_lends_env = [&](const Function& lit) {
    if (lit.parameters.empty() || lit.parameters[0].name != "$env" ||
        !lit.parameters[0].type.contains_borrow()) {
      return false;
    }
    if (lit.async_function && !lit.closure_captures.empty()) {
      return true;
    }
    if (lit.borrow_source == 0) {
      return true;
    }
    return lit.borrow_sources_more &&
           std::ranges::find(*lit.borrow_sources_more, size_t{0}) !=
               lit.borrow_sources_more->end();
  };
  const auto conforms = ClosureFnConformance(program, argument);
  if (HasThreadBail()) {
    return false;
  }
  if (conforms) {
    if (!p.fn_bound_lending && conforms->literal &&
        closure_lends_env(*conforms->literal)) {
      return false;
    }
    return kind_meets(conforms->mutable_body, conforms->once_body) &&
           same(*conforms->signature.params, *conforms->signature.element);
  }
  if (argument.interface_reference() && argument.element->fn_interface()) {
    if (p.fn_bound_lending) {
      return false;
    }
    const auto& fn = *argument.element;
    // A shared FnMut view cannot be called directly. Moving the view into an
    // FnMut or FnOnce parameter cannot grant exclusive access to its captures.
    const bool exclusive = argument.form == Type::MutableReference;
    if (fn.fn_interface_mutable() && !exclusive) {
      return false;
    }
    return kind_meets(exclusive, false) && same(*fn.params, *fn.element);
  }
  if (argument.form == Type::Parameter) {
    const GenericParam* resolved =
        own ? own : ScopeTypeParameter(program, argument);
    if (resolved && !resolved->fn_signature) {
      resolved = nullptr;
    }
    if (resolved && resolved->fn_bound_lending && !p.fn_bound_lending) {
      return false;
    }
    return resolved &&
           kind_meets(resolved->fn_bound_mutable, resolved->fn_bound_once) &&
           same(*resolved->fn_signature->params,
                *resolved->fn_signature->element);
  }
  return false;
}

}  // namespace Agni
