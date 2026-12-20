#include "sema/generics/marker_bounds.h"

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
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/plain_bounds.h"
#include "sema/types/facts.h"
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
    for (const auto& unit : program.units) {
      if (unit->module.name == module &&
          span.m_End <= unit->source->m_Text.size()) {
        origins->push_back(
            {std::move(role), unit->source->Locate(span), std::move(message)});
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
    return "`" + display_diagnostic_type(program, t) + "`";
  };
  const char* marker = kind == MarkerKind::kShare      ? "Share"
                       : kind == MarkerKind::kTransfer ? "Transfer"
                                                       : "ReloadSafe";
  switch (t.form) {
    case Type::Parameter:
      if (const auto* p = ScopeTypeParameter(program, t);
          p && (kind == MarkerKind::kShare      ? p->share_bound
                : kind == MarkerKind::kTransfer ? p->transfer_bound
                                                : p->reload_safe_bound)) {
        return true;
      }
      return fail([&] {
        return shown() + " has no `" + display_diagnostic_type(program, t) +
               ": " + marker + "` bound";
      });
    case Type::Pointer:
    case Type::ConstPointer:
      return fail([&] { return shown() + " is a raw pointer"; });
    case Type::Interface:
      return fail(
          [&] { return shown() + " is an interface (dynamic type unknown)"; });
    case Type::FnPointer:
      if (kind == MarkerKind::kReloadSafe) {
        return fail([&] { return shown() + " is a function pointer"; });
      }
      return true;
    case Type::SharedReference:
    case Type::MutableReference: {
      if (kind == MarkerKind::kReloadSafe) {
        return fail([&] { return shown() + " is a borrowed reference"; });
      }
      if (t.form == Type::MutableReference && kind == MarkerKind::kTransfer &&
          t.element->fn_interface_transfer()) {
        return true;
      }
      if (t.element->form == Type::Interface) {
        return fail([&] { return shown() + " is an interface reference"; });
      }
      // `&T`: both need T Share; `&mut T`: the same marker of T.
      const MarkerKind inner_kind =
          t.form == Type::SharedReference ? MarkerKind::kShare : kind;
      std::string inner;
      if (MarkerRule(program, *t.element, inner_kind, walk,
                     why ? &inner : nullptr)) {
        return true;
      }
      return fail([&] { return "its referent " + inner; });
    }
    case Type::Owner:
      if (kind == MarkerKind::kTransfer && t.element->fn_interface_transfer()) {
        return true;
      }
      if (t.element->form == Type::Interface) {
        return fail([&] { return shown() + " owns an interface value"; });
      }
      [[fallthrough]];
    case Type::Array:
    case Type::Optional: {
      std::string inner;
      if (MarkerRule(program, *t.element, kind, walk, why ? &inner : nullptr)) {
        return true;
      }
      return fail([&] { return "its element " + inner; });
    }
    case Type::Result: {
      std::string inner;
      if (!MarkerRule(program, *t.element, kind, walk,
                      why ? &inner : nullptr)) {
        return fail([&] { return "its value " + inner; });
      }
      if (!MarkerRule(program, *t.error, kind, walk, why ? &inner : nullptr)) {
        return fail([&] { return "its error " + inner; });
      }
      return true;
    }
    case Type::Tuple:
      if (t.params) {
        for (const auto& elem : *t.params) {
          std::string inner;
          if (!MarkerRule(program, elem, kind, walk, why ? &inner : nullptr)) {
            return fail([&] { return "its element " + inner; });
          }
        }
        return true;
      }
      return false;
    case Type::Named:
      break;
  }
  if (t.traits && t.traits->interior_root && kind == MarkerKind::kShare) {
    return fail(
        [&] { return shown() + " is InteriorMut (mutable behind `&`)"; });
  }
  const std::string& name = t.name.str();
  if (kind == MarkerKind::kReloadSafe &&
      ((t.traits && t.traits->borrows) || t.ref_struct() ||
       name.find("$closure") != std::string::npos)) {
    return fail([&] { return shown() + " carries borrows or closure state"; });
  }
  const auto fields_hold = [&](const std::vector<Field>& fields,
                               const std::string& owner,
                               const std::string& module, bool capture) {
    for (const auto& field : fields) {
      std::string inner;
      if (!MarkerRule(program, field.type, kind, walk,
                      why ? &inner : nullptr)) {
        return fail([&] {
          if (walk.origins && ValidIdentifier(field.name)) {
            walk.Origin(program, module, field.span,
                        capture ? "capture" : "field",
                        std::string(capture ? "capture '" : "field '") +
                            field.name + "' of type " +
                            display_diagnostic_type(program, field.type) +
                            " does not satisfy " + marker);
          }
          std::string text = "`";
          text += owner;
          text += '.';
          text += field.name;
          text += ": ";
          text += display_diagnostic_type(program, field.type);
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
        {MarkerKind::kShare, marker_need_share},
        {MarkerKind::kTransfer, marker_need_transfer},
        {MarkerKind::kReloadSafe, marker_need_reload_safe},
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
            text += i < generics.size() ? generics[i].name : std::string("?");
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
  if (program.structures) {
    if (auto found = program.structures->find(name);
        found != program.structures->end()) {
      if (!walk.First(found->second, kind)) {
        return true;
      }
      const auto& s = *found->second;
      const auto* root = s.instance_of ? s.instance_of : &s;
      if (const auto* fn = root->async_fn;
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
            walk.Origin(program, root->module_name, fn->span, "contract",
                        "this operation is @task::" + std::string(policy));
            return "operation '" + fn->name +
                   "' is @task::" + std::string(policy);
          });
        }
        for (size_t i = 0; i < fn->parameters.size(); ++i) {
          const auto& p = fn->parameters[i];
          const auto* type = &p.type;
          if (s.instance_of) {
            if (!s.async_slots.empty() && i >= s.async_slots.size()) {
              return false;
            }
            const size_t index =
                s.async_slots.empty() ? i : s.async_slots[i].value;
            if (index >= s.fields.size()) {
              return false;
            }
            type = &s.fields[index].type;
          }
          std::string inner;
          if (!MarkerRule(program, *type, kind, walk, why ? &inner : nullptr)) {
            return fail([&] {
              walk.Origin(program, root->module_name, p.span, "declaration",
                          "the operation holds parameter '" + p.name + "'");
              return "operation '" + fn->name + "' holds parameter '" + p.name +
                     "': " + inner;
            });
          }
        }
        return true;
      }
      const bool negated = kind == MarkerKind::kShare ? root->not_share
                           : kind == MarkerKind::kTransfer
                               ? root->not_transfer
                               : root->not_reload_safe;
      if (negated) {
        const Span opt_span = kind == MarkerKind::kShare ? root->not_share_span
                              : kind == MarkerKind::kTransfer
                                  ? root->not_transfer_span
                                  : root->not_reload_safe_span;
        return fail([&] {
          walk.Origin(program, root->module_name, opt_span, "opt-out",
                      "opted out of " + std::string(marker) + " here");
          const std::string at =
              LocateDeclSpan(program, root->module_name, opt_span);
          return shown() + " opted out of " + marker +
                 (at.empty() ? std::string() : " at " + at);
        });
      }
      const bool opted = kind == MarkerKind::kShare ? root->unsafe_share
                         : kind == MarkerKind::kTransfer
                             ? root->unsafe_transfer
                             : root->unsafe_reload_safe;
      if (opted) {
        const auto& needs = kind == MarkerKind::kShare ? root->share_needs
                            : kind == MarkerKind::kTransfer
                                ? root->transfer_needs
                                : root->reload_safe_needs;
        return override_holds(root->generics, needs, s.instance_args);
      }
      return fields_hold(
          s.fields, why ? display_diagnostic_type(program, t) : std::string(),
          root->module_name, root->closure != nullptr);
    }
  }
  if (program.enumerations) {
    if (auto found = program.enumerations->find(name);
        found != program.enumerations->end()) {
      if (!walk.First(found->second, kind)) {
        return true;
      }
      const auto& e = *found->second;
      const auto* root = e.instance_of ? e.instance_of : &e;
      const bool negated = kind == MarkerKind::kShare ? root->not_share
                           : kind == MarkerKind::kTransfer
                               ? root->not_transfer
                               : root->not_reload_safe;
      if (negated) {
        const Span opt_span = kind == MarkerKind::kShare ? root->not_share_span
                              : kind == MarkerKind::kTransfer
                                  ? root->not_transfer_span
                                  : root->not_reload_safe_span;
        return fail([&] {
          walk.Origin(program, root->module_name, opt_span, "opt-out",
                      "opted out of " + std::string(marker) + " here");
          const std::string at =
              LocateDeclSpan(program, root->module_name, opt_span);
          return shown() + " opted out of " + marker +
                 (at.empty() ? std::string() : " at " + at);
        });
      }
      const bool opted = kind == MarkerKind::kShare ? root->unsafe_share
                         : kind == MarkerKind::kTransfer
                             ? root->unsafe_transfer
                             : root->unsafe_reload_safe;
      if (opted) {
        const auto& needs = kind == MarkerKind::kShare ? root->share_needs
                            : kind == MarkerKind::kTransfer
                                ? root->transfer_needs
                                : root->reload_safe_needs;
        return override_holds(root->generics, needs, e.instance_args);
      }
      for (const auto& variant : e.variants) {
        if (!fields_hold(
                variant.fields,
                display_diagnostic_type(program, t) + "." + variant.name,
                root->module_name, false)) {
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
  if (owner && parameter.span.m_Start < parameter.span.m_End &&
      parameter.span.m_End <= owner->source->m_Text.size()) {
    origins.push_back({"contract", owner->source->Locate(parameter.span),
                       "'" + parameter.name + "' requires " + bound + " here"});
  }
  // The recursive walk unwinds from the failing leaf. Present the contract and
  // the outer capture or field before its nested cause.
  std::ranges::reverse(origins);
  RecordThreadStop(source, std::move(diagnostic));
}

}  // namespace Agni
