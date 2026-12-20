#include "sema/passes/MarkerDeclarations.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// H4.1 / LC3 / LC6: conformance to builtin marker or capability (`Share`,
// `Transfer`, `ReloadSafe`, `Copy`, `Plain`, not a user item so named).
bool IsMarkerOverride(const Unit& unit, const ConformanceDecl& decl) {
  const std::string path = decl.m_InterfaceType.m_Name;
  return (path == "Share" || path == "Transfer" || path == "ReloadSafe" ||
          path == "Copy" || path == "Plain" || path == "NoDrop" ||
          path == "Owned") &&
         !HasScopeItem(unit, path);
}

namespace {
// R5c.1 slice 3 (D-R5c.11, D-C294): conditional conformance `Box<T: ops::Eq>
// impl ops::Eq;` in Box's own module (the one statement form a local type
// keeps: a declaration head has no place for conditions). It becomes a list
// item of Box (owner set, statement cleared) whose statement_generics are the
// conditions: only instances whose args meet them conform
// (satisfies_interface), and a bounded member `fn Box<T: ops::Eq>.eq` may serve
// it.
bool ConditionalConformance(Module& module, ConformanceDecl& decl) {
  const std::string target = decl.m_Target.m_Name.Str();
  const auto same_params = [&](const std::vector<GenericParam>& generics) {
    if (generics.size() != decl.m_StatementGenerics.size()) {
      return false;
    }
    for (size_t i = 0; i < generics.size(); ++i) {
      const auto& sg = decl.m_StatementGenerics[i];
      if (generics[i].m_ConstType) {
        if (!ConstHeadParamMatches(generics[i], sg)) {
          return false;
        }
      } else if (generics[i].m_Name != sg.m_Name || sg.m_ConstType) {
        return false;
      }
    }
    return true;
  };
  for (size_t i = 0; i < module.m_Structures.size(); ++i) {
    if (module.m_Structures[i].m_Name == target &&
        same_params(module.m_Structures[i].m_Generics)) {
      decl.m_Owner = i;
      decl.m_OwnerEnumeration = false;
      decl.m_Statement = false;
      return true;
    }
  }
  for (size_t i = 0; i < module.m_Enumerations.size(); ++i) {
    if (module.m_Enumerations[i].m_Name == target &&
        same_params(module.m_Enumerations[i].m_Generics)) {
      decl.m_Owner = i;
      decl.m_OwnerEnumeration = true;
      decl.m_Statement = false;
      return true;
    }
  }
  return false;
}
// H4.1 (spec 12 rule 7, history.md#memory-model E): whether a `///` line sits
// directly above the declaration whose first token is at `offset`. RF2.d.6
// (D1097): a declaration's span starts at its first `@` annotation, so the
// `///` block may sit above the annotations or between them and the head
// (`@layout::align(8)` / `/// invariant` / `struct X impl ..`).
std::string_view TrimmedLine(std::string_view text, size_t from, size_t to) {
  auto line = text.substr(from, to - from);
  const size_t first = line.find_first_not_of(" \t");
  return first == std::string_view::npos ? std::string_view{}
                                         : line.substr(first);
}
bool DocCommentAbove(std::string_view text, size_t offset) {
  size_t line_from = offset == 0 ? 0 : text.rfind('\n', offset - 1);
  line_from =
      line_from == std::string_view::npos || offset == 0 ? 0 : line_from + 1;
  // Downward from the span start: `@` annotation lines, then any `///` before
  // the head.
  for (size_t at = line_from;
       TrimmedLine(text, at, text.size()).starts_with('@');) {
    const size_t end = text.find('\n', at);
    if (end == std::string_view::npos) {
      break;
    }
    at = end + 1;
    const size_t next_end = std::min(text.find('\n', at), text.size());
    if (TrimmedLine(text, at, next_end).starts_with("///")) {
      return true;
    }
  }
  // Upward: the line directly above, skipping annotation lines.
  while (line_from > 0) {
    const size_t end = line_from - 1;  // the '\n' ending the line above
    const size_t previous =
        end == 0 ? std::string_view::npos : text.rfind('\n', end - 1);
    const size_t from = previous == std::string_view::npos ? 0 : previous + 1;
    auto line = TrimmedLine(text, from, end);
    if (line.starts_with("///")) {
      return true;
    }
    if (!line.starts_with('@')) {
      return false;
    }
    line_from = from;
  }
  return false;
}
// H4.1b / LC3 / LC6: per-parameter needs for statement forms (`need_mode`:
// 0=markers, 1=Copy promise, 2=Plain promise, 3=opt-out).
std::vector<uint8_t> MarkerNeeds(Unit& unit, const ConformanceDecl& decl,
                                 const std::vector<GenericParam>& generics,
                                 uint8_t need_mode, SemaBailKind& bail) {
  bail = SemaBailKind::None;
  auto& source = *unit.m_Source;
  const std::string& path = decl.m_InterfaceType.m_Name;
  const char* cond_code = need_mode == 1         ? "E0102"
                          : need_mode == 2       ? "E0832"
                          : path == "ReloadSafe" ? "E0864"
                                                 : "E0863";
  std::vector<uint8_t> needs;
  std::vector<std::pair<std::string, Span>> names;
  bool any = false;
  if (!decl.m_StatementGenerics.empty()) {
    for (const auto& p : decl.m_StatementGenerics) {
      if (need_mode == 3 && !p.m_Bounds.empty()) {
        bail = FailNonThrowing(
            source, cond_code,
            "`impl not " + path +
                "` cannot have conditional type-parameter bounds",
            p.m_Span);
        return {};
      }
      names.emplace_back(p.m_Name, p.m_Span);
      uint8_t need = 0;
      for (const auto& bound : p.m_Bounds) {
        if (HasScopeItem(unit, bound) || p.m_ConstType) {
          std::string msg = "unsupported conditional parameter bound '";
          msg += p.m_Name;
          msg += ": ";
          msg += bound;
          msg += "' on `";
          msg += path;
          msg += '`';
          bail = FailNonThrowing(source, cond_code, msg, p.m_Span);
          return {};
        }
        if (need_mode == 1) {
          if (bound != "Copy" && bound != "Plain") {
            bail = FailNonThrowing(
                source, "E0102",
                "a `Copy` promise bounds its parameters by `Copy` or "
                "`Plain` only; '" +
                    p.m_Name + ": " + bound + "' is not allowed",
                p.m_Span);
            return {};
          }
          need |= bound == "Copy" ? k_MarkerNeedCopy : k_MarkerNeedPlain;
        } else if (need_mode == 2) {
          if (bound != "Plain") {
            bail = FailNonThrowing(
                source, "E0832",
                "a `Plain` promise bounds its parameters by `Plain` "
                "only; '" +
                    p.m_Name + ": " + bound + "' is not allowed",
                p.m_Span);
            return {};
          }
          need |= k_MarkerNeedPlain;
        } else {
          if (bound != "Share" && bound != "Transfer" &&
              bound != "ReloadSafe") {
            std::string message =
                "a marker statement bounds its parameters by "
                "`Share` / `Transfer` / `ReloadSafe` only; '";
            message += p.m_Name;
            message += ": ";
            message += bound;
            message += "' is not a marker condition";
            auto d = diagnostic_rules::error(
                source, diagnostic_rules::marker_condition, p.m_Span,
                std::move(message), "constrain-marker",
                "Review the declaration and restrict its conditions to marker "
                "bounds.");
            d.m_Facts->m_Place = p.m_Name;
            if (decl.m_InterfaceSpan.m_Start < decl.m_InterfaceSpan.m_End &&
                decl.m_InterfaceSpan.m_End <= source.m_Text.size()) {
              d.m_Facts->m_Origin.push_back(
                  {"contract", source.Locate(decl.m_InterfaceSpan),
                   "this marker depends on the condition"});
            }
            bail = RecordStop(source, std::move(d));
            return {};
          }
          need |= bound == "Share"      ? k_MarkerNeedShare
                  : bound == "Transfer" ? k_MarkerNeedTransfer
                                        : k_MarkerNeedReloadSafe;
        }
      }
      any = any || need != 0;
      needs.push_back(need);
    }
  } else if (decl.m_Target.m_Args) {
    for (const auto& argument : *decl.m_Target.m_Args) {
      if (argument.m_Value || argument.m_Type.m_Form != Type::Form::Named ||
          argument.m_Type.m_Args ||
          argument.m_Type.m_Name.Str().find("::") != std::string::npos) {
        auto d = diagnostic_rules::error(
            source, diagnostic_rules::marker_arguments, decl.m_TargetSpan,
            "a capability statement names the type's parameters "
            "(`Wrap<T: Copy> impl Copy;`), not type arguments",
            "declare-marker",
            "Review the declaration for every instance before naming the "
            "declared "
            "parameters.");
        if (argument.m_Span.m_Start < argument.m_Span.m_End &&
            argument.m_Span.m_End <= source.m_Text.size()) {
          d.m_Facts->m_Origin.push_back(
              {"expression", source.Locate(argument.m_Span),
               "this argument is not a parameter name"});
        }
        bail = RecordStop(source, std::move(d));
        return {};
      }
      names.emplace_back(argument.m_Type.m_Name.Str(), argument.m_Span);
      needs.push_back(0);
    }
  }
  if (needs.size() != generics.size() &&
      (!needs.empty() || !generics.empty())) {
    std::string message = "'";
    message += decl.m_Target.m_Name.Str();
    message += "' has ";
    message += std::to_string(generics.size());
    message += " type parameter(s); the statement names ";
    message += std::to_string(needs.size());
    bail = FailNonThrowing(source, "E0102", message, decl.m_TargetSpan);
    return {};
  }
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i].first != generics[i].m_Name) {
      std::string message =
          "a capability statement names the type's parameters as "
          "declared: '";
      message += generics[i].m_Name;
      message += "', not '";
      message += names[i].first;
      message += "' (a head is every instance, not one type argument)";
      auto d = diagnostic_rules::error(
          source, diagnostic_rules::marker_parameters, names[i].second,
          std::move(message), "declare-marker",
          "Use the declared parameter names in order after reviewing the "
          "declaration.");
      if (generics[i].m_Span.m_Start < generics[i].m_Span.m_End &&
          generics[i].m_Span.m_End <= source.m_Text.size()) {
        d.m_Facts->m_Origin.push_back(
            {"declaration", source.Locate(generics[i].m_Span),
             "parameter '" + generics[i].m_Name + "' is declared here"});
      }
      bail = RecordStop(source, std::move(d));
      return {};
    }
  }
  return any ? needs : std::vector<uint8_t>{};
}
}  // namespace
// H4.1: `struct T impl unsafe Share { .. }` / `impl unsafe Transfer` sets the
// declaration's override before any bound reads it; the declaration needs a
// `///` invariant comment (E0863). The safe spelling `impl Share` is E0863 too
// (the property is inferred). H4.1b (D-H4.2): the statement form `Mutex<T:
// Transfer> impl unsafe Share;` (in the type's own module only, the marker
// exception to E0415; `///` above the statement) grants the marker to the
// instances whose arguments meet the head's bounds (marker_rule).
void RegisterMarkerOverrides(Unit& unit, DeclarationRecovery& recovery) {
  auto& module = unit.m_Module;
  auto& source = *unit.m_Source;
  std::set<std::pair<std::string, uint8_t>>
      seen;  // (type, capability) already declared
  for (auto& decl : module.m_Conformances) {
    const std::string path = decl.m_InterfaceType.m_Name;
    if (!IsMarkerOverride(unit, decl)) {
      if (decl.m_Negated) {
        recovery.Check(source, decl, [&]() -> SemaBailKind {
          return FailNonThrowing(
              source, "E0863",
              "`impl not " + path +
                  "` is not supported; `impl not ...` supports only `Share`, "
                  "`Transfer`, `ReloadSafe`, and `Copy`",
              decl.m_InterfaceSpan);
        });
        continue;
      }
      if (!decl.m_StatementGenerics.empty() &&
          !ConditionalConformance(module, decl)) {
        const bool may_be_foreign_or_opt =
            (decl.m_Target.m_Name == "Option" && !decl.m_Target.m_Args &&
             !HasScopeItem(unit, "Option")) ||
            (decl.m_Target.m_Name == "Result" && !decl.m_Target.m_Args &&
             !HasScopeItem(unit, "Result")) ||
            decl.m_Target.m_Name.Str().find('.') != std::string::npos;
        if (!may_be_foreign_or_opt) {
          recovery.Check(source, decl, [&]() -> SemaBailKind {
            return FailNonThrowing(
                source, "E0102",
                "a bounded statement head (`Box<T: ops::Eq> impl ops::Eq;`) "
                "names a generic struct / enum of this module and all its "
                "parameters in order, or `Option<T: ...>` / a module-qualified "
                "foreign generic type, or a conditional capability promise / "
                "marker statement",
                decl.m_TargetSpan);
          });
        }
      }
      continue;
    }
    recovery.Check(source, decl, [&]() -> SemaBailKind {
      const bool is_copy = path == "Copy";
      const bool is_plain = path == "Plain";
      const bool is_reload_safe = path == "ReloadSafe";
      const char* cap_code = is_plain         ? "E0832"
                             : is_copy        ? "E0102"
                             : is_reload_safe ? "E0864"
                                              : "E0863";
      if (decl.m_InterfaceType.m_Args) {
        return FailNonThrowing(source, cap_code,
                               "'" + path + "' takes no type arguments",
                               decl.m_InterfaceSpan);
      }
      if (decl.m_Negated && is_plain) {
        return FailNonThrowing(
            source, "E0863",
            "`impl not Plain` is not supported; `impl not ...` supports only "
            "`Share`, `Transfer`, `ReloadSafe`, and `Copy`",
            decl.m_InterfaceSpan);
      }
      if (!decl.m_Negated && !decl.m_UnsafeMarker && !is_copy && !is_plain) {
        std::string message = "'";
        message += path;
        message +=
            "' is inferred from the type's parts; a type whose invariant makes "
            "it safe anyway writes `impl unsafe ";
        message += path;
        message += "` with a `///` comment stating that invariant";
        if (is_reload_safe) {
          return FailNonThrowing(source, "E0864", message, decl.m_InterfaceSpan);
        }
        auto d = diagnostic_rules::error(
            source, diagnostic_rules::marker_inferred, decl.m_InterfaceSpan,
            std::move(message), "declare-marker",
            "Remove the explicit marker and let the "
            "compiler check the type's fields.");
        if (decl.m_InterfaceSpan.m_Start < decl.m_InterfaceSpan.m_End &&
            decl.m_InterfaceSpan.m_End <= source.m_Text.size()) {
          d.m_Facts->m_Origin.push_back(
              {"declaration", source.Locate(decl.m_InterfaceSpan),
               path + " is inferred structurally"});
        }
        return RecordStop(source, std::move(d));
      }
      if ((is_copy || is_plain) && decl.m_UnsafeMarker) {
        return FailNonThrowing(
            source, cap_code,
            "'" + path +
                "' is structurally checked and cannot be asserted unsafely",
            decl.m_Span);
      }
      const uint8_t kind_id = path == "Share"        ? 0
                              : path == "Transfer"   ? 1
                              : path == "ReloadSafe" ? 2
                              : is_copy              ? 3
                                                     : 4;
      const std::string target = decl.m_Target.m_Name.Str();
      Structure* structure = nullptr;
      Enumeration* enumeration = nullptr;
      Span owner_span;
      if (decl.m_Statement || !decl.m_Owner) {
        for (auto& s : module.m_Structures) {
          if (s.m_Name == target) {
            structure = &s;
          }
        }
        for (auto& e : module.m_Enumerations) {
          if (e.m_Name == target) {
            enumeration = &e;
          }
        }
        if (decl.m_Target.m_Form != Type::Form::Named || (!structure && !enumeration)) {
          const bool is_builtin =
              decl.m_Target.m_Form == Type::Form::Named && !decl.m_Target.m_Args &&
              (decl.m_Target.Integer() || decl.m_Target.Floating() ||
               target == "bool" || target == "char" || target == "void");
          if ((is_copy || is_plain) && !decl.m_Negated && is_builtin) {
            std::string msg = "'";
            msg += path;
            msg += "' on primitive type '";
            msg += target;
            msg += "' is built in and cannot be declared";
            return FailNonThrowing(source, cap_code, msg, decl.m_TargetSpan);
          }
          std::string message =
              decl.m_Negated
                  ? "a capability opt-out `" + QualifierText(decl.m_Target) +
                        " impl not " + path + ";`"
              : (is_copy || is_plain)
                  ? "a capability promise `" + QualifierText(decl.m_Target) +
                        " impl " + path + ";`"
                  : "a marker statement `" + QualifierText(decl.m_Target) +
                        " impl unsafe " + path + ";`";
          message += " belongs in the module that declares the type";
          return FailNonThrowing(source, "E0415", message, decl.m_TargetSpan);
        }
        owner_span = decl.m_TargetSpan;
      } else if (decl.m_OwnerEnumeration) {
        enumeration = &module.m_Enumerations[*decl.m_Owner];
        owner_span = enumeration->m_Span;
      } else {
        structure = &module.m_Structures[*decl.m_Owner];
        owner_span = structure->m_Span;
      }
      if ((is_copy || is_plain) && !decl.m_Negated) {
        const bool is_public =
            structure ? structure->m_PublicSymbol : enumeration->m_PublicSymbol;
        if (!is_public) {
          std::string msg = "'";
          msg += target;
          msg += "' is private; `";
          msg += path;
          msg += "` is inferred privately and only `pub` types declare `impl ";
          msg += path;
          msg += '`';
          return FailNonThrowing(source, cap_code, msg, decl.m_Span);
        }
      }
      if (!seen.insert({target, kind_id}).second) {
        std::string message = "'";
        message += target;
        message += "' already declares ";
        message += path;
        message += "; at most one `";
        message += decl.m_Negated         ? "impl not " + path
                   : decl.m_UnsafeMarker ? "impl unsafe " + path
                                        : "impl " + path;
        message +=
            "` per type (list or statement), and opt-in cannot conflict with "
            "opt-out";
        return FailNonThrowing(source, "E0418", message, decl.m_Span);
      }
      if (!decl.m_Negated && !is_copy && !is_plain &&
          !DocCommentAbove(source.m_Text, owner_span.m_Start)) {
        std::string message = "`impl unsafe ";
        message += path;
        message += "` on '";
        message += target;
        message += "' needs a `///` comment directly above the ";
        message += decl.m_Statement ? "statement" : "declaration";
        message += " stating the invariant that makes it ";
        message += path;
        if (is_reload_safe) {
          return FailNonThrowing(source, "E0864", message, decl.m_Span);
        }
        auto d = diagnostic_rules::error(
            source, diagnostic_rules::marker_invariant, decl.m_Span,
            std::move(message), "assert-marker",
            "Remove the assertion or document the reviewed invariant directly "
            "above "
            "it.");
        d.m_Facts->m_Place = target;
        if (owner_span.m_Start < owner_span.m_End &&
            owner_span.m_End <= source.m_Text.size()) {
          d.m_Facts->m_Origin.push_back(
              {"declaration", source.Locate(owner_span),
               "the " + path + " assertion requires an invariant here"});
        }
        return RecordStop(source, std::move(d));
      }
      const auto& generics =
          structure ? structure->m_Generics : enumeration->m_Generics;
      std::vector<uint8_t> needs;
      if (decl.m_Statement) {
        const uint8_t need_mode = decl.m_Negated ? 3
                                  : is_copy    ? 1
                                  : is_plain   ? 2
                                               : 0;
        SemaBailKind needs_bail = SemaBailKind::None;
        needs = MarkerNeeds(unit, decl, generics, need_mode, needs_bail);
        if (needs_bail != SemaBailKind::None) {
          return needs_bail;
        }
      }
      const auto apply_target = [&](auto* item) {
        if (decl.m_Negated) {
          if (kind_id == 0) {
            item->m_NotShare = true;
            item->m_NotShareSpan = decl.m_Span;
          } else if (kind_id == 1) {
            item->m_NotTransfer = true;
            item->m_NotTransferSpan = decl.m_Span;
          } else if (kind_id == 2) {
            item->m_NotReloadSafe = true;
            item->m_NotReloadSafeSpan = decl.m_Span;
          } else {
            item->m_NotCopy = true;
            item->m_NotCopySpan = decl.m_Span;
          }
          return;
        }
        if (kind_id == 0) {
          item->m_UnsafeShare = true;
          item->m_ShareNeeds = std::move(needs);
        } else if (kind_id == 1) {
          item->m_UnsafeTransfer = true;
          item->m_TransferNeeds = std::move(needs);
        } else if (kind_id == 2) {
          item->m_UnsafeReloadSafe = true;
          item->m_ReloadSafeNeeds = std::move(needs);
        } else if (kind_id == 3) {
          item->m_PromisedCopy = true;
          item->m_PromisedCopySpan = decl.m_Span;
          item->m_CopyNeeds = std::move(needs);
        } else {
          item->m_PromisedPlain = true;
          item->m_PromisedPlainSpan = decl.m_Span;
          item->m_PlainNeeds = std::move(needs);
        }
      };
      if (structure) {
        apply_target(structure);
      } else {
        apply_target(enumeration);
      }
      return SemaBailKind::None;
    });
  }
}

}  // namespace Agni
