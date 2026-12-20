#include "sema/generics/instance_bounds.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/callable_bounds.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/parameters.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/structural_bounds.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
std::string InstanceBoundMessage(const Program& program, const Type& argument,
                                 const std::string& bound,
                                 const std::string& parameter,
                                 const std::string& owner) {
  return "type " + display_diagnostic_type(program, argument) +
         " does not implement " + bound + ", required by the bound of '" +
         parameter + "' in " + display_diagnostic_type(program, Type{owner});
}

void CheckInstanceBoundParam(Program& program,
                             const std::vector<GenericParam>& generics,
                             size_t i, const std::vector<Type>& args,
                             const std::string& name, Unit& use, Span span,
                             bool allow_defer, bool& deferred_out) {
  const auto& p = generics[i];
  const auto& argument = args[i];
  const GenericParam* declared = nullptr;
  if (argument.form == Type::Parameter) {
    declared = ScopeTypeParameter(program, argument);
    if (!declared) {
      return;  // a projection `T.Name` or a parameter outside any scope: not
               // checked
    }
  } else if (TypeMentionsParameter(argument)) {
    return;  // a parametric composite (`S<Opt<T>>`): checked per concrete
             // instance
  }
  const auto unmet = [&](const std::string& bound_name, const char* code,
                         const std::string& hint = {}) {
    Source* err_src_ptr = ActiveUnitSource(use);
    if (!err_src_ptr) {
      return;
    }
    auto& err_src = *err_src_ptr;
    auto message =
        InstanceBoundMessage(program, argument, bound_name, p.name, name);
    if (std::string_view(code) == "E0863" ||
        std::string_view(code) == "E0864") {
      RejectMarkerBound(program, err_src, span, argument, p,
                        BoundOwner(program, generics), bound_name,
                        "instantiate-type", std::move(message), hint);
      return;
    }
    message += BoundFailureTail(program, bound_name, argument);
    message += hint;
    RecordThreadStop(err_src, code, std::move(message), span);
  };
  const bool defer_copy =
      allow_defer && p.copy_bound && !declared && ReadsNominalCopy(argument);
  const bool defer_plain =
      allow_defer && p.plain_bound && !declared && ReadsNominalPlain(argument);
  const bool defer_share =
      allow_defer && p.share_bound && !declared && ReadsNominalMarker(argument);
  const bool defer_transfer = allow_defer && p.transfer_bound && !declared &&
                              ReadsNominalMarker(argument);
  const bool defer_reload = allow_defer && p.reload_safe_bound && !declared &&
                            ReadsNominalReloadSafe(argument);
  if (defer_copy || defer_plain || defer_share || defer_transfer ||
      defer_reload) {
    deferred_out = true;
    return;
  }
  if (p.copy_bound && !(declared ? declared->copy_bound || declared->plain_bound
                                 : argument.copyable())) {
    unmet("Copy", "E0102");
    return;
  }
  if (p.fn_signature) {
    const Type expected =
        substitute_type_params(program, generics, args, *p.fn_signature);
    if (HasThreadBail()) {
      return;
    }
    const bool satisfies =
        SatisfiesFnBound(program, p, expected, argument, declared);
    if (HasThreadBail()) {
      return;
    }
    if (!satisfies) {
      unmet(std::string(p.fn_bound_once      ? "FnOnce"
                        : p.fn_bound_mutable ? "FnMut"
                                             : "Fn") +
                display_diagnostic_type(program, expected).substr(2),
            "E0414");
      return;
    }
  }
  if (p.plain_bound &&
      !(declared ? declared->plain_bound : PlainType(program, argument))) {
    unmet("Plain", "E0832");
    return;
  }
  if (p.share_bound && !MarkerType(program, argument, true)) {
    unmet("Share", "E0863");
    return;
  }
  if (p.transfer_bound && !MarkerType(program, argument, false)) {
    unmet("Transfer", "E0863");
    return;
  }
  if (p.reload_safe_bound &&
      !MarkerType(program, argument, MarkerKind::kReloadSafe)) {
    unmet("ReloadSafe", "E0864");
    return;
  }
  if (p.record_bound && !is_meta_record(program, argument)) {
    unmet("meta::Record", "E0102");
    return;
  }
  if (p.enum_bound && !is_meta_enum(program, argument)) {
    unmet("meta::Enum", "E0102");
    return;
  }
  if (p.no_drop_bound && !SatisfiesNoDrop(argument, declared)) {
    unmet("NoDrop", "E0102");
    return;
  }
  if (p.owned_bound && !SatisfiesOwned(argument, declared)) {
    unmet("Owned", "E0102");
    return;
  }
  for (size_t j = 0; j < p.interfaces.size(); ++j) {
    const auto* interface = p.interfaces[j].second;
    const auto& written =
        j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{};
    const bool satisfies = SatisfiesBound(program, argument, interface, written);
    if (HasThreadBail()) {
      return;
    }
    if (!satisfies) {
      unmet(BoundDisplay(program, interface, written), "E0414",
            MissingBoundHint(program, argument, interface));
      return;
    }
    Source* use_src = ActiveUnitSource(use);
    if (!use_src) {
      return;
    }
    CheckOutputIsSelf(program, p, j, argument,
                      display_diagnostic_type(program, Type{name}), *use_src,
                      span);
    if (HasThreadBail()) {
      return;
    }
  }
}

}  // namespace

void RecheckBounds(Program& program, const DeferredBoundCheck& check) {
  if (!check.generics) {
    return;
  }
  for (const size_t i : check.param_indices) {
    bool dummy = false;
    CheckInstanceBoundParam(program, *check.generics, i, check.args,
                            check.owner, *check.unit, check.span, false, dummy);
    if (HasThreadBail()) {
      return;
    }
  }
}

// R4c c5 slice 3 (D478): an instance's args meet its template's bounds. A
// parameter arg
// (`S<T>` in generic code) needs the same bound on its own declaration; a
// concrete one needs Copy / a conformance (checked once every impl is known:
// Program::instance_bound_checks).
void CheckInstanceBounds(Program& program,
                         const std::vector<GenericParam>& generics,
                         const std::vector<Type>& args, const std::string& name,
                         Unit& use, Span span) {
  const bool allow_defer =
      !program.traits_final || ActiveInstanceNesting(program) > 0;
  std::vector<size_t> deferred_indices;
  for (size_t i = 0; i < generics.size() && i < args.size(); ++i) {
    bool deferred = false;
    CheckInstanceBoundParam(program, generics, i, args, name, use, span,
                            allow_defer, deferred);
    if (HasThreadBail()) {
      return;
    }
    if (deferred) {
      deferred_indices.push_back(i);
    }
  }
  if (!deferred_indices.empty()) {
    ActiveDeferredBounds(program).push_back(
        {&use, span, name, &generics, args, std::move(deferred_indices)});
  }
}

}  // namespace Agni
