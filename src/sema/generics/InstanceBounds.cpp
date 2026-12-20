#include "sema/generics/InstanceBounds.hpp"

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
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
std::string InstanceBoundMessage(const Program& program, const Type& argument,
                                 const std::string& bound,
                                 const std::string& parameter,
                                 const std::string& owner) {
  return "type " + DisplayDiagnosticType(program, argument) +
         " does not implement " + bound + ", required by the bound of '" +
         parameter + "' in " + DisplayDiagnosticType(program, Type{owner});
}

void CheckInstanceBoundParam(Program& program,
                             const std::vector<GenericParam>& generics,
                             size_t i, const std::vector<Type>& args,
                             const std::string& name, Unit& use, Span span,
                             bool allow_defer, bool& deferred_out) {
  const auto& p = generics[i];
  const auto& argument = args[i];
  const GenericParam* declared = nullptr;
  if (argument.m_Form == Type::Form::Parameter) {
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
        InstanceBoundMessage(program, argument, bound_name, p.m_Name, name);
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
      allow_defer && p.m_CopyBound && !declared && ReadsNominalCopy(argument);
  const bool defer_plain =
      allow_defer && p.m_PlainBound && !declared && ReadsNominalPlain(argument);
  const bool defer_share =
      allow_defer && p.m_ShareBound && !declared && ReadsNominalMarker(argument);
  const bool defer_transfer = allow_defer && p.m_TransferBound && !declared &&
                              ReadsNominalMarker(argument);
  const bool defer_reload = allow_defer && p.m_ReloadSafeBound && !declared &&
                            ReadsNominalReloadSafe(argument);
  if (defer_copy || defer_plain || defer_share || defer_transfer ||
      defer_reload) {
    deferred_out = true;
    return;
  }
  if (p.m_CopyBound && !(declared ? declared->m_CopyBound || declared->m_PlainBound
                                 : argument.Copyable())) {
    unmet("Copy", "E0102");
    return;
  }
  if (p.m_FnSignature) {
    const Type expected =
        substitute_type_params(program, generics, args, *p.m_FnSignature);
    if (HasThreadBail()) {
      return;
    }
    const bool satisfies =
        SatisfiesFnBound(program, p, expected, argument, declared);
    if (HasThreadBail()) {
      return;
    }
    if (!satisfies) {
      unmet(std::string(p.m_FnBoundOnce      ? "FnOnce"
                        : p.m_FnBoundMutable ? "FnMut"
                                             : "Fn") +
                DisplayDiagnosticType(program, expected).substr(2),
            "E0414");
      return;
    }
  }
  if (p.m_PlainBound &&
      !(declared ? declared->m_PlainBound : PlainType(program, argument))) {
    unmet("Plain", "E0832");
    return;
  }
  if (p.m_ShareBound && !MarkerType(program, argument, true)) {
    unmet("Share", "E0863");
    return;
  }
  if (p.m_TransferBound && !MarkerType(program, argument, false)) {
    unmet("Transfer", "E0863");
    return;
  }
  if (p.m_ReloadSafeBound &&
      !MarkerType(program, argument, MarkerKind::kReloadSafe)) {
    unmet("ReloadSafe", "E0864");
    return;
  }
  if (p.m_RecordBound && !is_meta_record(program, argument)) {
    unmet("meta::Record", "E0102");
    return;
  }
  if (p.m_EnumBound && !is_meta_enum(program, argument)) {
    unmet("meta::Enum", "E0102");
    return;
  }
  if (p.m_NoDropBound && !SatisfiesNoDrop(argument, declared)) {
    unmet("NoDrop", "E0102");
    return;
  }
  if (p.m_OwnedBound && !SatisfiesOwned(argument, declared)) {
    unmet("Owned", "E0102");
    return;
  }
  for (size_t j = 0; j < p.m_Interfaces.size(); ++j) {
    const auto* interface = p.m_Interfaces[j].second;
    const auto& written =
        j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : std::vector<Type>{};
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
                      DisplayDiagnosticType(program, Type{name}), *use_src,
                      span);
    if (HasThreadBail()) {
      return;
    }
  }
}

}  // namespace

void RecheckBounds(Program& program, const DeferredBoundCheck& check) {
  if (!check.m_Generics) {
    return;
  }
  for (const size_t i : check.m_ParamIndices) {
    bool dummy = false;
    CheckInstanceBoundParam(program, *check.m_Generics, i, check.m_Args,
                            check.m_Owner, *check.m_Unit, check.m_Span, false, dummy);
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
      !program.m_TraitsFinal || ActiveInstanceNesting(program) > 0;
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
