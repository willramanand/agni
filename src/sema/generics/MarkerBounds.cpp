#include "sema/generics/MarkerBounds.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni {

namespace {

// Each marker query is a conjunction. Visit each resolved nominal instance once
// per marker, keeping the coinductive assumption on a back edge. The first
// failure ends the entire walk, so no provisional answer escapes a cycle or a
// parameter scope.
struct MarkerWalk {
  std::unordered_map<const void*, uint8_t> visited;
  // The explanatory walk follows the same failing branch as the structural
  // check. Record only the declarations on that branch, in their own units.
  std::vector<DiagnosticOrigin>* origins = nullptr;
  void Origin(const Program& program, const std::string& module, Span span,
              std::string role, std::string message) const {
    if (!origins || span.m_Start >= span.m_End) {
      return;
    }
    for (const auto& unit : program.m_Units) {
      if (unit->m_Module.m_Name == module &&
          span.m_End <= unit->m_Source->m_Text.size()) {
        origins->push_back(
            {std::move(role), unit->m_Source->Locate(span), std::move(message)});
        return;
      }
    }
  }
  bool First(const void* instance, MarkerKind kind) {
    auto& seen = visited[instance];
    const auto bit = static_cast<uint8_t>(1u << static_cast<unsigned>(kind));
    if ((seen & bit) != 0) {
      return false;
    }
    seen |= bit;
    return true;
  }
};
// H4.1 (spec 12 rules 6-7) + RO.7 (`ReloadSafe`): explain why `t` fails
// `Share`, `Transfer`, or `ReloadSafe`. Settled subtrees short-circuit in O(1)
// via TypeCapabilities().
bool MarkerRule(const Program& program, const Type& t, MarkerKind kind,
                MarkerWalk& walk, std::string* why) {
  const auto caps_has = [&](const Type& ty, MarkerKind k) {
    const Caps c = TypeCapabilities(program, ty);
    return k == MarkerKind::kShare      ? c.m_Share
           : k == MarkerKind::kTransfer ? c.m_Transfer
                                        : c.m_ReloadSafe;
  };
  if (caps_has(t, kind)) {
    return true;
  }
  const auto fail = [&](auto&& reason) {
    if (why) {
      *why = reason();
    }
    return false;
  };
  const auto shown = [&] {
    return "`" + DisplayDiagnosticType(program, t) + "`";
  };
  const char* marker = kind == MarkerKind::kShare      ? "Share"
                       : kind == MarkerKind::kTransfer ? "Transfer"
                                                       : "ReloadSafe";
  switch (t.m_Form) {
    case Type::Form::Parameter:
      if (const auto* p = ScopeTypeParameter(program, t);
          p && (kind == MarkerKind::kShare      ? p->m_ShareBound
                : kind == MarkerKind::kTransfer ? p->m_TransferBound
                                                : p->m_ReloadSafeBound)) {
        return true;
      }
      return fail([&] {
        return shown() + " has no `" + DisplayDiagnosticType(program, t) +
               ": " + marker + "` bound";
      });
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
      return fail([&] { return shown() + " is a raw pointer"; });
    case Type::Form::Interface:
      return fail(
          [&] { return shown() + " is an interface (dynamic type unknown)"; });
    case Type::Form::FnPointer:
      if (kind == MarkerKind::kReloadSafe) {
        return fail([&] { return shown() + " is a function pointer"; });
      }
      return true;
    case Type::Form::SharedReference:
    case Type::Form::MutableReference: {
      if (kind == MarkerKind::kReloadSafe) {
        return fail([&] { return shown() + " is a borrowed reference"; });
      }
      if (t.m_Form == Type::Form::MutableReference && kind == MarkerKind::kTransfer &&
          t.m_Element->FnInterfaceTransfer()) {
        return true;
      }
      if (t.m_Element->m_Form == Type::Form::Interface) {
        return fail([&] { return shown() + " is an interface reference"; });
      }
      // `&T`: both need T Share; `&mut T`: the same marker of T.
      const MarkerKind inner_kind =
          t.m_Form == Type::Form::SharedReference ? MarkerKind::kShare : kind;
      std::string inner;
      if (MarkerRule(program, *t.m_Element, inner_kind, walk,
                     why ? &inner : nullptr)) {
        return true;
      }
      return fail([&] { return "its referent " + inner; });
    }
    case Type::Form::Owner:
      if (kind == MarkerKind::kTransfer && t.m_Element->FnInterfaceTransfer()) {
        return true;
      }
      if (t.m_Element->m_Form == Type::Form::Interface) {
        return fail([&] { return shown() + " owns an interface value"; });
      }
      [[fallthrough]];
    case Type::Form::Array:
    case Type::Form::Optional: {
      std::string inner;
      if (MarkerRule(program, *t.m_Element, kind, walk, why ? &inner : nullptr)) {
        return true;
      }
      return fail([&] { return "its element " + inner; });
    }
    case Type::Form::Result: {
      std::string inner;
      if (!MarkerRule(program, *t.m_Element, kind, walk,
                      why ? &inner : nullptr)) {
        return fail([&] { return "its value " + inner; });
      }
      if (!MarkerRule(program, *t.m_Error, kind, walk, why ? &inner : nullptr)) {
        return fail([&] { return "its error " + inner; });
      }
      return true;
    }
    case Type::Form::Tuple:
      if (t.m_Params) {
        for (const auto& elem : *t.m_Params) {
          std::string inner;
          if (!MarkerRule(program, elem, kind, walk, why ? &inner : nullptr)) {
            return fail([&] { return "its element " + inner; });
          }
        }
        return true;
      }
      return false;
    case Type::Form::Named:
      break;
  }
  if (t.m_Traits && t.m_Traits->m_InteriorRoot && kind == MarkerKind::kShare) {
    return fail(
        [&] { return shown() + " is InteriorMut (mutable behind `&`)"; });
  }
  const std::string& name = t.m_Name.Str();
  if (kind == MarkerKind::kReloadSafe &&
      ((t.m_Traits && t.m_Traits->m_Borrows) || t.RefStruct() ||
       name.find("$closure") != std::string::npos)) {
    return fail([&] { return shown() + " carries borrows or closure state"; });
  }
  const auto fields_hold = [&](const std::vector<Field>& fields,
                               const std::string& owner,
                               const std::string& module, bool capture) {
    for (const auto& field : fields) {
      std::string inner;
      if (!MarkerRule(program, field.m_Type, kind, walk,
                      why ? &inner : nullptr)) {
        return fail([&] {
          if (walk.origins && ValidIdentifier(field.m_Name)) {
            walk.Origin(program, module, field.m_Span,
                        capture ? "capture" : "field",
                        std::string(capture ? "capture '" : "field '") +
                            field.m_Name + "' of type " +
                            DisplayDiagnosticType(program, field.m_Type) +
                            " does not satisfy " + marker);
          }
          std::string text = "`";
          text += owner;
          text += '.';
          text += field.m_Name;
          text += ": ";
          text += DisplayDiagnosticType(program, field.m_Type);
          text += "` -> ";
          text += inner;
          return text;
        });
      }
    }
    return true;
  };
  const auto override_holds = [&](const std::vector<GenericParam>& generics,
                                  const std::vector<uint8_t>& needs,
                                  const std::vector<Type>& args) {
    static constexpr std::pair<MarkerKind, uint8_t> kTable[] = {
        {MarkerKind::kShare, k_MarkerNeedShare},
        {MarkerKind::kTransfer, k_MarkerNeedTransfer},
        {MarkerKind::kReloadSafe, k_MarkerNeedReloadSafe},
    };
    for (size_t i = 0; i < needs.size() && i < args.size(); ++i) {
      for (const auto& [req_kind, bit] : kTable) {
        if (!(needs[i] & bit)) {
          continue;
        }
        std::string inner;
        if (!MarkerRule(program, args[i], req_kind, walk,
                        why ? &inner : nullptr)) {
          return fail([&] {
            const char* req_name = req_kind == MarkerKind::kShare ? "Share"
                                   : req_kind == MarkerKind::kTransfer
                                       ? "Transfer"
                                       : "ReloadSafe";
            std::string text = shown();
            text += " opts in only when its parameter '";
            text += i < generics.size() ? generics[i].m_Name : std::string("?");
            text += "' is ";
            text += req_name;
            text += "; its argument ";
            text += inner;
            return text;
          });
        }
      }
    }
    return true;
  };
  if (program.m_Structures) {
    if (auto found = program.m_Structures->find(name);
        found != program.m_Structures->end()) {
      if (!walk.First(found->second, kind)) {
        return true;
      }
      const auto& s = *found->second;
      const auto* root = s.m_InstanceOf ? s.m_InstanceOf : &s;
      if (const auto* fn = root->m_AsyncFn;
          fn && kind != MarkerKind::kReloadSafe) {
        // Async callers see a stable contract, even after the transform
        // replaces the placeholder fields with a frame. A generic instance
        // starts with substituted parameter fields. In a laid-out frame the
        // same parameters occupy the first slots, before all locals and
        // children. Never consult the instance's transient Function pointer
        // after partitioning.
        const auto policy = TaskPolicy(*fn);
        if (policy == "local" ||
            (kind == MarkerKind::kShare && policy == "no_share")) {
          return fail([&] {
            walk.Origin(program, root->m_ModuleName, fn->m_Span, "contract",
                        "this operation is @task::" + std::string(policy));
            return "operation '" + fn->m_Name +
                   "' is @task::" + std::string(policy);
          });
        }
        for (size_t i = 0; i < fn->m_Parameters.size(); ++i) {
          const auto& p = fn->m_Parameters[i];
          const auto* type = &p.m_Type;
          if (s.m_InstanceOf) {
            if (!s.m_AsyncSlots.empty() && i >= s.m_AsyncSlots.size()) {
              return false;
            }
            const size_t index =
                s.m_AsyncSlots.empty() ? i : s.m_AsyncSlots[i].m_Value;
            if (index >= s.m_Fields.size()) {
              return false;
            }
            type = &s.m_Fields[index].m_Type;
          }
          std::string inner;
          if (!MarkerRule(program, *type, kind, walk, why ? &inner : nullptr)) {
            return fail([&] {
              walk.Origin(program, root->m_ModuleName, p.m_Span, "declaration",
                          "the operation holds parameter '" + p.m_Name + "'");
              return "operation '" + fn->m_Name + "' holds parameter '" + p.m_Name +
                     "': " + inner;
            });
          }
        }
        return true;
      }
      const bool negated = kind == MarkerKind::kShare ? root->m_NotShare
                           : kind == MarkerKind::kTransfer
                               ? root->m_NotTransfer
                               : root->m_NotReloadSafe;
      if (negated) {
        const Span opt_span = kind == MarkerKind::kShare ? root->m_NotShareSpan
                              : kind == MarkerKind::kTransfer
                                  ? root->m_NotTransferSpan
                                  : root->m_NotReloadSafeSpan;
        return fail([&] {
          walk.Origin(program, root->m_ModuleName, opt_span, "opt-out",
                      "opted out of " + std::string(marker) + " here");
          const std::string at =
              LocateDeclSpan(program, root->m_ModuleName, opt_span);
          return shown() + " opted out of " + marker +
                 (at.empty() ? std::string() : " at " + at);
        });
      }
      const bool opted = kind == MarkerKind::kShare ? root->m_UnsafeShare
                         : kind == MarkerKind::kTransfer
                             ? root->m_UnsafeTransfer
                             : root->m_UnsafeReloadSafe;
      if (opted) {
        const auto& needs = kind == MarkerKind::kShare ? root->m_ShareNeeds
                            : kind == MarkerKind::kTransfer
                                ? root->m_TransferNeeds
                                : root->m_ReloadSafeNeeds;
        return override_holds(root->m_Generics, needs, s.m_InstanceArgs);
      }
      return fields_hold(
          s.m_Fields, why ? DisplayDiagnosticType(program, t) : std::string(),
          root->m_ModuleName, root->m_Closure != nullptr);
    }
  }
  if (program.m_Enumerations) {
    if (auto found = program.m_Enumerations->find(name);
        found != program.m_Enumerations->end()) {
      if (!walk.First(found->second, kind)) {
        return true;
      }
      const auto& e = *found->second;
      const auto* root = e.m_InstanceOf ? e.m_InstanceOf : &e;
      const bool negated = kind == MarkerKind::kShare ? root->m_NotShare
                           : kind == MarkerKind::kTransfer
                               ? root->m_NotTransfer
                               : root->m_NotReloadSafe;
      if (negated) {
        const Span opt_span = kind == MarkerKind::kShare ? root->m_NotShareSpan
                              : kind == MarkerKind::kTransfer
                                  ? root->m_NotTransferSpan
                                  : root->m_NotReloadSafeSpan;
        return fail([&] {
          walk.Origin(program, root->m_ModuleName, opt_span, "opt-out",
                      "opted out of " + std::string(marker) + " here");
          const std::string at =
              LocateDeclSpan(program, root->m_ModuleName, opt_span);
          return shown() + " opted out of " + marker +
                 (at.empty() ? std::string() : " at " + at);
        });
      }
      const bool opted = kind == MarkerKind::kShare ? root->m_UnsafeShare
                         : kind == MarkerKind::kTransfer
                             ? root->m_UnsafeTransfer
                             : root->m_UnsafeReloadSafe;
      if (opted) {
        const auto& needs = kind == MarkerKind::kShare ? root->m_ShareNeeds
                            : kind == MarkerKind::kTransfer
                                ? root->m_TransferNeeds
                                : root->m_ReloadSafeNeeds;
        return override_holds(root->m_Generics, needs, e.m_InstanceArgs);
      }
      for (const auto& variant : e.m_Variants) {
        if (!fields_hold(
                variant.m_Fields,
                DisplayDiagnosticType(program, t) + "." + variant.m_Name,
                root->m_ModuleName, false)) {
          return false;
        }
      }
      return true;
    }
  }
  // Scalars, bool, char, void and the other builtin leaves.
  return true;
}
}  // namespace
bool MarkerType(const Program& program, const Type& t, MarkerKind kind) {
  const Caps c = TypeCapabilities(program, t);
  return kind == MarkerKind::kShare      ? c.m_Share
         : kind == MarkerKind::kTransfer ? c.m_Transfer
                                         : c.m_ReloadSafe;
}
bool MarkerType(const Program& program, const Type& t, bool share) {
  return MarkerType(program, t,
                    share ? MarkerKind::kShare : MarkerKind::kTransfer);
}
// The E0863/E0864 tail: ": <path to the failing part>" or nothing.
std::string MarkerFailureTail(const Program& program, const Type& t,
                              MarkerKind kind) {
  if (MarkerType(program, t, kind)) {
    return {};
  }
  MarkerWalk walk;
  std::string why;
  MarkerRule(program, t, kind, walk, &why);
  return why.empty() ? std::string() : ": " + why;
}
std::string MarkerFailureTail(const Program& program, const Type& t,
                              bool share) {
  return MarkerFailureTail(program, t,
                           share ? MarkerKind::kShare : MarkerKind::kTransfer);
}
void RejectMarkerBound(const Program& program, Source& source,
                       Span span, const Type& argument,
                       const GenericParam& parameter,
                       const Unit* owner, const std::string& bound,
                       std::string operation, std::string message,
                       const std::string& hint) {
  const bool share = bound == "Share";
  const bool reload_safe = bound == "ReloadSafe";
  auto diagnostic = diagnostic_rules::error(
      source,
      share         ? diagnostic_rules::share_bound
      : reload_safe ? diagnostic_rules::reload_safe_bound
                    : diagnostic_rules::transfer_bound,
      span, std::move(message), std::move(operation),
      share ? "Use data that can be shared or keep access local to one thread."
      : reload_safe
          ? "Keep reload-unsafe state outside reload-persistent values."
          : "Pass transferable data or keep the owner on its original thread.");
  auto& origins = diagnostic.m_Facts->m_Origin;
  MarkerWalk walk;
  walk.origins = &origins;
  std::string why;
  MarkerRule(program, argument,
             share         ? MarkerKind::kShare
             : reload_safe ? MarkerKind::kReloadSafe
                           : MarkerKind::kTransfer,
             walk, &why);
  if (!why.empty()) {
    diagnostic.m_Message += ": " + why;
  }
  diagnostic.m_Message += hint;
  if (owner && parameter.m_Span.m_Start < parameter.m_Span.m_End &&
      parameter.m_Span.m_End <= owner->m_Source->m_Text.size()) {
    origins.push_back({"contract", owner->m_Source->Locate(parameter.m_Span),
                       "'" + parameter.m_Name + "' requires " + bound + " here"});
  }
  // The recursive walk unwinds from the failing leaf. Present the contract and
  // the outer capture or field before its nested cause.
  std::ranges::reverse(origins);
  RecordThreadStop(source, std::move(diagnostic));
}

}  // namespace Agni
